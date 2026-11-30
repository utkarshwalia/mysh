/*
 * E-VOTE : Online Voting Management System
 * ----------------------------------------
 * Backend : a small HTTP web server written in plain C (no extra libraries).
 * Frontend: HTML/CSS/JS pages in ./public that talk to this server's JSON API.
 *
 * Features
 *   - Voter registration (passwords stored only as a salted hash)
 *   - Voter login with random session tokens
 *   - One person, one vote (secret ballot: we never record WHO a voter chose)
 *   - Admin panel: add/remove candidates, start/close the election, reset
 *   - Results page (published only after the election is closed)
 *   - Data saved to a text file, every important action written to an audit log
 *
 * Build:  make            (same as: cc -Wall -std=c99 -o evote server.c)
 * Run:    ./evote         then open http://localhost:8080 in a browser
 *         ./evote share   lets other devices on the same Wi-Fi connect too
 */
#define _POSIX_C_SOURCE 200809L
#define _DARWIN_C_SOURCE        /* macOS: keep BSD socket definitions visible */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>   /* strncasecmp */
#include <ctype.h>
#include <stdarg.h>
#include <time.h>
#include <signal.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>

/* ------------------------------------------------------------------ */
/*  Configuration                                                      */
/* ------------------------------------------------------------------ */
#define PORT            8080
#define MAX_CANDIDATES  10
#define MAX_VOTERS      100
#define MAX_SESSIONS    50
#define NAME_LEN        50
#define PARTY_LEN       40
#define REQ_MAX         16384          /* biggest HTTP request we accept */
#define DATA_FILE       "voting_data.txt"
#define LOG_FILE        "audit_log.txt"
#define WEB_DIR         "public"
#define ADMIN_PASSWORD  "admin123"
#define SALT            "E-VOTE-2026"
#define FIRST_VOTER_ID  1001
#define LOG_LINES_SHOWN 20

enum { NOT_STARTED = 0, RUNNING = 1, CLOSED = 2 };   /* election states */

/* ------------------------------------------------------------------ */
/*  Data structures (the whole "database" lives in these arrays)       */
/* ------------------------------------------------------------------ */
typedef struct {
    int  id;
    char name[NAME_LEN];
    char party[PARTY_LEN];
    int  votes;
} Candidate;

typedef struct {
    int           id;
    char          name[NAME_LEN];
    unsigned long hash;        /* hash of the password, never the password */
    int           hasVoted;    /* 0 = no, 1 = yes */
} Voter;

typedef struct {
    char token[33];            /* 32 hex characters + '\0' */
    int  voterId;              /* 0 means "this is the admin" */
    int  used;
} Session;

static Candidate candidates[MAX_CANDIDATES];
static int       candidateCount = 0;
static Voter     voters[MAX_VOTERS];
static int       voterCount = 0;
static Session   sessions[MAX_SESSIONS];
static int       nextSession = 0;  /* circular: oldest session gets reused */
static int       electionStatus = NOT_STARTED;

/* ------------------------------------------------------------------ */
/*  Buf: a growing string, used to build JSON / CSV responses          */
/* ------------------------------------------------------------------ */
typedef struct { char *data; size_t len, cap; } Buf;

static Buf buf_new(void) {
    Buf b;
    b.cap = 1024;
    b.len = 0;
    b.data = malloc(b.cap);
    b.data[0] = '\0';
    return b;
}

/* printf-style append; grows the buffer when it is too small */
static void buf_add(Buf *b, const char *fmt, ...) {
    for (;;) {
        size_t room = b->cap - b->len;
        va_list ap;
        va_start(ap, fmt);
        int n = vsnprintf(b->data + b->len, room, fmt, ap);
        va_end(ap);
        if (n < 0) return;
        if ((size_t)n < room) { b->len += n; return; }
        b->cap = (b->cap + n + 1) * 2;
        b->data = realloc(b->data, b->cap);
    }
}

/* append a string as a JSON string literal: "..." with escaping */
static void buf_json_str(Buf *b, const char *s) {
    buf_add(b, "\"");
    for (; *s; s++) {
        unsigned char ch = (unsigned char)*s;
        if (ch == '"' || ch == '\\') buf_add(b, "\\%c", ch);
        else if (ch < 0x20)          buf_add(b, "\\u%04x", ch);
        else                         buf_add(b, "%c", ch);
    }
    buf_add(b, "\"");
}

/* ------------------------------------------------------------------ */
/*  Security helpers                                                   */
/* ------------------------------------------------------------------ */

/* djb2 hash of SALT + password. (Good enough for a lab demo;
   a real system would use bcrypt/argon2.) */
static unsigned long hash_pw(const char *pw) {
    unsigned long h = 5381;
    const char *p;
    for (p = SALT; *p; p++) h = h * 33 + (unsigned char)*p;
    for (p = pw;   *p; p++) h = h * 33 + (unsigned char)*p;
    return h;
}

/* 16 random bytes from the OS, written as 32 hex characters */
static void make_token(char out[33]) {
    unsigned char bytes[16];
    FILE *f = fopen("/dev/urandom", "rb");
    if (!f || fread(bytes, 1, sizeof bytes, f) != sizeof bytes) {
        for (int i = 0; i < 16; i++) bytes[i] = (unsigned char)rand();
    }
    if (f) fclose(f);
    for (int i = 0; i < 16; i++) sprintf(out + i * 2, "%02x", bytes[i]);
    out[32] = '\0';
}

static Session *new_session(int voterId) {
    Session *s = &sessions[nextSession];
    nextSession = (nextSession + 1) % MAX_SESSIONS;
    make_token(s->token);
    s->voterId = voterId;
    s->used = 1;
    return s;
}

static Session *find_session(const char *token) {
    if (token[0] == '\0') return NULL;
    for (int i = 0; i < MAX_SESSIONS; i++)
        if (sessions[i].used && strcmp(sessions[i].token, token) == 0)
            return &sessions[i];
    return NULL;
}

/* ------------------------------------------------------------------ */
/*  Audit log + file storage                                           */
/* ------------------------------------------------------------------ */
static void logev(const char *fmt, ...) {
    FILE *f = fopen(LOG_FILE, "a");
    if (!f) return;
    char when[32];
    time_t now = time(NULL);
    strftime(when, sizeof when, "%Y-%m-%d %H:%M:%S", localtime(&now));
    fprintf(f, "%s  ", when);
    va_list ap;
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fprintf(f, "\n");
    fclose(f);
}

/*
 * voting_data.txt format:
 *   <electionStatus>
 *   <candidateCount>
 *   id|name|party|votes        (one line per candidate)
 *   <voterCount>
 *   id|name|hash|hasVoted      (one line per voter)
 */
static void saveData(void) {
    FILE *f = fopen(DATA_FILE, "w");
    if (!f) { perror("saveData"); return; }
    fprintf(f, "%d\n%d\n", electionStatus, candidateCount);
    for (int i = 0; i < candidateCount; i++)
        fprintf(f, "%d|%s|%s|%d\n", candidates[i].id, candidates[i].name,
                candidates[i].party, candidates[i].votes);
    fprintf(f, "%d\n", voterCount);
    for (int i = 0; i < voterCount; i++)
        fprintf(f, "%d|%s|%lu|%d\n", voters[i].id, voters[i].name,
                voters[i].hash, voters[i].hasVoted);
    fclose(f);
}

static void loadData(void) {
    FILE *f = fopen(DATA_FILE, "r");
    if (!f) return;                      /* first run: nothing saved yet */
    char line[256];
    int n = 0;

    if (fgets(line, sizeof line, f)) electionStatus = atoi(line);
    if (fgets(line, sizeof line, f)) n = atoi(line);
    for (int i = 0; i < n && i < MAX_CANDIDATES && fgets(line, sizeof line, f); i++) {
        Candidate *c = &candidates[candidateCount];
        if (sscanf(line, "%d|%49[^|]|%39[^|]|%d", &c->id, c->name, c->party, &c->votes) == 4)
            candidateCount++;
    }
    if (fgets(line, sizeof line, f)) n = atoi(line);
    for (int i = 0; i < n && i < MAX_VOTERS && fgets(line, sizeof line, f); i++) {
        Voter *v = &voters[voterCount];
        if (sscanf(line, "%d|%49[^|]|%lu|%d", &v->id, v->name, &v->hash, &v->hasVoted) == 4)
            voterCount++;
    }
    fclose(f);
}

/* ------------------------------------------------------------------ */
/*  Form-data parsing: "name=Ravi+Kumar&password=abc%21"               */
/* ------------------------------------------------------------------ */
static int hexval(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* copy src[0..len) into out, turning '+' into ' ' and "%41" into 'A' */
static void url_decode(const char *src, size_t len, char *out, size_t outsz) {
    size_t o = 0;
    for (size_t i = 0; i < len && o + 1 < outsz; i++) {
        if (src[i] == '+') out[o++] = ' ';
        else if (src[i] == '%' && i + 2 < len && hexval(src[i+1]) >= 0 && hexval(src[i+2]) >= 0) {
            out[o++] = (char)(hexval(src[i+1]) * 16 + hexval(src[i+2]));
            i += 2;
        } else out[o++] = src[i];
    }
    out[o] = '\0';
}

/* find "key=value" inside src and decode the value into out ("" if missing) */
static void get_param(const char *src, const char *key, char *out, size_t outsz) {
    size_t klen = strlen(key);
    out[0] = '\0';
    const char *p = src;
    while (p && *p) {
        const char *end = strchr(p, '&');
        size_t plen = end ? (size_t)(end - p) : strlen(p);
        if (plen > klen && strncmp(p, key, klen) == 0 && p[klen] == '=') {
            url_decode(p + klen + 1, plen - klen - 1, out, outsz);
            return;
        }
        p = end ? end + 1 : NULL;
    }
}

/* remove characters that would break our file format ('|', newlines),
   then trim spaces at both ends */
static void clean_text(char *s) {
    for (char *p = s; *p; p++)
        if (*p == '|' || (unsigned char)*p < 0x20) *p = ' ';
    char *start = s;
    while (*start == ' ') start++;
    memmove(s, start, strlen(start) + 1);
    size_t n = strlen(s);
    while (n > 0 && s[n-1] == ' ') s[--n] = '\0';
}

/* ------------------------------------------------------------------ */
/*  HTTP responses                                                     */
/* ------------------------------------------------------------------ */
static void respond(int client, int code, const char *ctype,
                    const char *extraHeaders, const char *body, size_t len) {
    const char *text = code == 200 ? "OK" : code == 400 ? "Bad Request" :
                       code == 401 ? "Unauthorized" : code == 404 ? "Not Found" : "Error";
    char header[512];
    int h = snprintf(header, sizeof header,
        "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\n%s"
        "Cache-Control: no-store\r\nConnection: close\r\n\r\n",
        code, text, ctype, len, extraHeaders ? extraHeaders : "");
    send(client, header, h, 0);
    send(client, body, len, 0);
}

static void respond_json(int client, const char *json) {
    respond(client, 200, "application/json", NULL, json, strlen(json));
}

/* {"ok":false,"error":"..."} */
static void fail(int client, const char *msg) {
    Buf b = buf_new();
    buf_add(&b, "{\"ok\":false,\"error\":");
    buf_json_str(&b, msg);
    buf_add(&b, "}");
    respond_json(client, b.data);
    free(b.data);
}

static void serve_file(int client, const char *file, const char *ctype) {
    char path[256];
    snprintf(path, sizeof path, "%s/%s", WEB_DIR, file);
    FILE *f = fopen(path, "rb");
    if (!f) {
        const char *msg = "404 - file not found";
        respond(client, 404, "text/plain", NULL, msg, strlen(msg));
        return;
    }
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    rewind(f);
    char *data = malloc(size > 0 ? size : 1);
    size_t got = fread(data, 1, size, f);
    fclose(f);
    respond(client, 200, ctype, NULL, data, got);
    free(data);
}

/* ------------------------------------------------------------------ */
/*  Small lookup helpers                                               */
/* ------------------------------------------------------------------ */
static Voter *find_voter(int id) {
    for (int i = 0; i < voterCount; i++) if (voters[i].id == id) return &voters[i];
    return NULL;
}

static int votes_cast(void) {
    int n = 0;
    for (int i = 0; i < voterCount; i++) n += voters[i].hasVoted;
    return n;
}

/* returns the logged-in voter, or NULL (and sends an error) */
static Voter *require_voter(int client, const char *body) {
    char token[64];
    get_param(body, "token", token, sizeof token);
    Session *s = find_session(token);
    Voter *v = (s && s->voterId != 0) ? find_voter(s->voterId) : NULL;
    if (!v) fail(client, "Please log in again.");
    return v;
}

/* returns 1 if the token belongs to the admin, else sends an error */
static int require_admin(int client, const char *params) {
    char token[64];
    get_param(params, "token", token, sizeof token);
    Session *s = find_session(token);
    if (s && s->voterId == 0) return 1;
    fail(client, "Admin login required.");
    return 0;
}

/* ------------------------------------------------------------------ */
/*  API: public                                                        */
/* ------------------------------------------------------------------ */

/* GET /api/status -> election state + candidates (votes only when CLOSED) */
static void api_status(int client) {
    Buf b = buf_new();
    buf_add(&b, "{\"ok\":true,\"status\":%d,\"totalVoters\":%d,\"votesCast\":%d,\"candidates\":[",
            electionStatus, voterCount, votes_cast());
    for (int i = 0; i < candidateCount; i++) {
        buf_add(&b, "%s{\"id\":%d,\"name\":", i ? "," : "", candidates[i].id);
        buf_json_str(&b, candidates[i].name);
        buf_add(&b, ",\"party\":");
        buf_json_str(&b, candidates[i].party);
        buf_add(&b, ",\"votes\":%d}", electionStatus == CLOSED ? candidates[i].votes : -1);
    }
    buf_add(&b, "]}");
    respond_json(client, b.data);
    free(b.data);
}

/* POST /api/register  name, password -> new voter ID */
static void api_register(int client, const char *body) {
    char name[NAME_LEN], password[64];
    get_param(body, "name", name, sizeof name);
    get_param(body, "password", password, sizeof password);
    clean_text(name);

    if (electionStatus == CLOSED)     { fail(client, "The election is closed."); return; }
    if (name[0] == '\0')              { fail(client, "Name is required."); return; }
    if (strlen(password) < 4)         { fail(client, "Password must be at least 4 characters."); return; }
    if (voterCount >= MAX_VOTERS)     { fail(client, "Voter list is full."); return; }

    Voter *v = &voters[voterCount];
    v->id = voterCount ? voters[voterCount - 1].id + 1 : FIRST_VOTER_ID;
    strcpy(v->name, name);
    v->hash = hash_pw(password);
    v->hasVoted = 0;
    voterCount++;
    saveData();
    logev("Voter registered: ID %d (%s)", v->id, v->name);

    char json[64];
    snprintf(json, sizeof json, "{\"ok\":true,\"voterId\":%d}", v->id);
    respond_json(client, json);
}

/* POST /api/login  id, password -> session token */
static void api_login(int client, const char *body) {
    char idStr[16], password[64];
    get_param(body, "id", idStr, sizeof idStr);
    get_param(body, "password", password, sizeof password);

    Voter *v = find_voter(atoi(idStr));
    if (!v || v->hash != hash_pw(password)) {
        logev("Failed login for voter ID %s", idStr);
        fail(client, "Wrong Voter ID or password.");
        return;
    }
    Session *s = new_session(v->id);
    logev("Voter %d logged in", v->id);

    Buf b = buf_new();
    buf_add(&b, "{\"ok\":true,\"token\":\"%s\",\"id\":%d,\"name\":", s->token, v->id);
    buf_json_str(&b, v->name);
    buf_add(&b, "}");
    respond_json(client, b.data);
    free(b.data);
}

/* POST /api/me  token -> who am I, have I voted? */
static void api_me(int client, const char *body) {
    Voter *v = require_voter(client, body);
    if (!v) return;
    Buf b = buf_new();
    buf_add(&b, "{\"ok\":true,\"id\":%d,\"hasVoted\":%s,\"name\":", v->id, v->hasVoted ? "true" : "false");
    buf_json_str(&b, v->name);
    buf_add(&b, "}");
    respond_json(client, b.data);
    free(b.data);
}

/* POST /api/vote  token, candidate */
static void api_vote(int client, const char *body) {
    Voter *v = require_voter(client, body);
    if (!v) return;

    char cidStr[16];
    get_param(body, "candidate", cidStr, sizeof cidStr);
    int cid = atoi(cidStr);

    if (electionStatus != RUNNING) { fail(client, "Voting is not open right now."); return; }
    if (v->hasVoted)               { fail(client, "You have already voted."); return; }

    for (int i = 0; i < candidateCount; i++) {
        if (candidates[i].id == cid) {
            candidates[i].votes++;
            v->hasVoted = 1;
            saveData();
            /* secret ballot: log THAT they voted, not WHOM they voted for */
            logev("Voter %d cast a vote", v->id);
            respond_json(client, "{\"ok\":true}");
            return;
        }
    }
    fail(client, "Please choose a valid candidate.");
}

/* POST /api/logout  token */
static void api_logout(int client, const char *body) {
    char token[64];
    get_param(body, "token", token, sizeof token);
    Session *s = find_session(token);
    if (s) s->used = 0;
    respond_json(client, "{\"ok\":true}");
}

/* ------------------------------------------------------------------ */
/*  API: admin                                                         */
/* ------------------------------------------------------------------ */

/* POST /api/admin/login  password */
static void api_admin_login(int client, const char *body) {
    char password[64];
    get_param(body, "password", password, sizeof password);
    if (strcmp(password, ADMIN_PASSWORD) != 0) {
        logev("Failed admin login");
        fail(client, "Wrong admin password.");
        return;
    }
    Session *s = new_session(0);
    logev("Admin logged in");
    char json[96];
    snprintf(json, sizeof json, "{\"ok\":true,\"token\":\"%s\"}", s->token);
    respond_json(client, json);
}

/* POST /api/admin/stats -> full picture: live votes, voters, recent log */
static void api_admin_stats(int client, const char *body) {
    if (!require_admin(client, body)) return;
    Buf b = buf_new();
    buf_add(&b, "{\"ok\":true,\"status\":%d,\"votesCast\":%d,\"candidates\":[",
            electionStatus, votes_cast());
    for (int i = 0; i < candidateCount; i++) {
        buf_add(&b, "%s{\"id\":%d,\"votes\":%d,\"name\":", i ? "," : "",
                candidates[i].id, candidates[i].votes);
        buf_json_str(&b, candidates[i].name);
        buf_add(&b, ",\"party\":");
        buf_json_str(&b, candidates[i].party);
        buf_add(&b, "}");
    }
    buf_add(&b, "],\"voters\":[");
    for (int i = 0; i < voterCount; i++) {
        buf_add(&b, "%s{\"id\":%d,\"hasVoted\":%s,\"name\":", i ? "," : "",
                voters[i].id, voters[i].hasVoted ? "true" : "false");
        buf_json_str(&b, voters[i].name);
        buf_add(&b, "}");
    }

    /* keep only the last LOG_LINES_SHOWN lines of the audit log */
    char lines[LOG_LINES_SHOWN][256];
    int total = 0;
    FILE *f = fopen(LOG_FILE, "r");
    if (f) {
        char line[256];
        while (fgets(line, sizeof line, f)) {
            line[strcspn(line, "\n")] = '\0';
            strcpy(lines[total % LOG_LINES_SHOWN], line);
            total++;
        }
        fclose(f);
    }
    buf_add(&b, "],\"log\":[");
    int first = total > LOG_LINES_SHOWN ? total - LOG_LINES_SHOWN : 0;
    for (int i = first; i < total; i++) {
        if (i > first) buf_add(&b, ",");
        buf_json_str(&b, lines[i % LOG_LINES_SHOWN]);
    }
    buf_add(&b, "]}");
    respond_json(client, b.data);
    free(b.data);
}

/* POST /api/admin/add  name, party */
static void api_admin_add(int client, const char *body) {
    if (!require_admin(client, body)) return;
    char name[NAME_LEN], party[PARTY_LEN];
    get_param(body, "name", name, sizeof name);
    get_param(body, "party", party, sizeof party);
    clean_text(name);
    clean_text(party);
    if (party[0] == '\0') strcpy(party, "Independent");

    if (electionStatus != NOT_STARTED)     { fail(client, "Candidates can only be changed before the election starts."); return; }
    if (name[0] == '\0')                   { fail(client, "Candidate name is required."); return; }
    if (candidateCount >= MAX_CANDIDATES)  { fail(client, "Maximum number of candidates reached."); return; }

    int maxId = 0;
    for (int i = 0; i < candidateCount; i++)
        if (candidates[i].id > maxId) maxId = candidates[i].id;

    Candidate *c = &candidates[candidateCount++];
    c->id = maxId + 1;
    strcpy(c->name, name);
    strcpy(c->party, party);
    c->votes = 0;
    saveData();
    logev("Admin added candidate %d: %s (%s)", c->id, c->name, c->party);
    respond_json(client, "{\"ok\":true}");
}

/* POST /api/admin/remove  id */
static void api_admin_remove(int client, const char *body) {
    if (!require_admin(client, body)) return;
    if (electionStatus != NOT_STARTED) { fail(client, "Candidates can only be changed before the election starts."); return; }
    char idStr[16];
    get_param(body, "id", idStr, sizeof idStr);
    int id = atoi(idStr);
    for (int i = 0; i < candidateCount; i++) {
        if (candidates[i].id == id) {
            logev("Admin removed candidate %d: %s", id, candidates[i].name);
            /* shift everything after it one place to the left */
            for (int j = i; j < candidateCount - 1; j++) candidates[j] = candidates[j + 1];
            candidateCount--;
            saveData();
            respond_json(client, "{\"ok\":true}");
            return;
        }
    }
    fail(client, "Candidate not found.");
}

/* POST /api/admin/status  status=1 (start) or 2 (close) */
static void api_admin_status(int client, const char *body) {
    if (!require_admin(client, body)) return;
    char s[8];
    get_param(body, "status", s, sizeof s);
    int want = atoi(s);

    if (want == RUNNING) {
        if (electionStatus != NOT_STARTED) { fail(client, "Election has already been started."); return; }
        if (candidateCount < 2)            { fail(client, "Add at least 2 candidates first."); return; }
        electionStatus = RUNNING;
        logev("Admin STARTED the election");
    } else if (want == CLOSED) {
        if (electionStatus != RUNNING)     { fail(client, "Election is not running."); return; }
        electionStatus = CLOSED;
        logev("Admin CLOSED the election (%d votes cast)", votes_cast());
    } else {
        fail(client, "Unknown status."); return;
    }
    saveData();
    respond_json(client, "{\"ok\":true}");
}

/* POST /api/admin/reset -> new election: zero votes, keep voters & candidates */
static void api_admin_reset(int client, const char *body) {
    if (!require_admin(client, body)) return;
    for (int i = 0; i < candidateCount; i++) candidates[i].votes = 0;
    for (int i = 0; i < voterCount; i++)     voters[i].hasVoted = 0;
    electionStatus = NOT_STARTED;
    saveData();
    logev("Admin RESET the election");
    respond_json(client, "{\"ok\":true}");
}

/* GET /api/admin/export?token=... -> results.csv download */
static void api_admin_export(int client, const char *query) {
    if (!require_admin(client, query)) return;
    Buf b = buf_new();
    buf_add(&b, "Candidate ID,Name,Party,Votes\n");
    for (int i = 0; i < candidateCount; i++)
        buf_add(&b, "%d,\"%s\",\"%s\",%d\n", candidates[i].id, candidates[i].name,
                candidates[i].party, candidates[i].votes);
    buf_add(&b, "\nTotal voters,%d\nVotes cast,%d\n", voterCount, votes_cast());
    respond(client, 200, "text/csv",
            "Content-Disposition: attachment; filename=\"results.csv\"\r\n", b.data, b.len);
    free(b.data);
    logev("Admin exported results as CSV");
}

/* ------------------------------------------------------------------ */
/*  Request handling: read -> parse -> route                           */
/* ------------------------------------------------------------------ */

/* value of the Content-Length header (0 if absent) */
static int content_length(const char *req) {
    const char *p = req;
    while ((p = strchr(p, '\n')) != NULL) {
        p++;
        if (strncasecmp(p, "Content-Length:", 15) == 0) return atoi(p + 15);
    }
    return 0;
}

static void handle(int client) {
    static char req[REQ_MAX + 1];
    int total = 0, n;
    char *bodyStart = NULL;

    /* 1. read until we have the headers AND the whole body */
    while (total < REQ_MAX && (n = recv(client, req + total, REQ_MAX - total, 0)) > 0) {
        total += n;
        req[total] = '\0';
        char *hdrEnd = strstr(req, "\r\n\r\n");
        if (hdrEnd) {
            bodyStart = hdrEnd + 4;
            if (total >= (bodyStart - req) + content_length(req)) break;
        }
    }
    if (!bodyStart) return;   /* broken or empty request */

    /* 2. parse "GET /path?query HTTP/1.1" */
    char method[8], path[256];
    if (sscanf(req, "%7s %255s", method, path) != 2) return;
    char *query = strchr(path, '?');
    if (query) *query++ = '\0'; else query = "";
    int isGet  = strcmp(method, "GET") == 0;
    int isPost = strcmp(method, "POST") == 0;
    const char *body = bodyStart;

    /* 3. route the request (only these exact paths are served) */
    if (isGet && (!strcmp(path, "/") || !strcmp(path, "/index.html")))
                                                      serve_file(client, "index.html", "text/html");
    else if (isGet && !strcmp(path, "/vote"))         serve_file(client, "vote.html",  "text/html");
    else if (isGet && !strcmp(path, "/admin"))        serve_file(client, "admin.html", "text/html");
    else if (isGet && !strcmp(path, "/result"))       serve_file(client, "result.html","text/html");
    else if (isGet && !strcmp(path, "/style.css"))    serve_file(client, "style.css",  "text/css");
    else if (isGet && !strcmp(path, "/app.js"))       serve_file(client, "app.js",     "application/javascript");
    else if (isGet && !strcmp(path, "/api/status"))   api_status(client);
    else if (isGet && !strcmp(path, "/api/admin/export")) api_admin_export(client, query);
    else if (isPost && !strcmp(path, "/api/register"))     api_register(client, body);
    else if (isPost && !strcmp(path, "/api/login"))        api_login(client, body);
    else if (isPost && !strcmp(path, "/api/logout"))       api_logout(client, body);
    else if (isPost && !strcmp(path, "/api/me"))           api_me(client, body);
    else if (isPost && !strcmp(path, "/api/vote"))         api_vote(client, body);
    else if (isPost && !strcmp(path, "/api/admin/login"))  api_admin_login(client, body);
    else if (isPost && !strcmp(path, "/api/admin/stats"))  api_admin_stats(client, body);
    else if (isPost && !strcmp(path, "/api/admin/add"))    api_admin_add(client, body);
    else if (isPost && !strcmp(path, "/api/admin/remove")) api_admin_remove(client, body);
    else if (isPost && !strcmp(path, "/api/admin/status")) api_admin_status(client, body);
    else if (isPost && !strcmp(path, "/api/admin/reset"))  api_admin_reset(client, body);
    else {
        const char *msg = "404 - page not found";
        respond(client, 404, "text/plain", NULL, msg, strlen(msg));
    }
}

/* ------------------------------------------------------------------ */
/*  main: open a TCP socket and serve requests forever                 */
/* ------------------------------------------------------------------ */
int main(int argc, char *argv[]) {
    int share = argc > 1 && strcmp(argv[1], "share") == 0;

    signal(SIGPIPE, SIG_IGN);   /* don't crash if a browser disconnects early */
    srand((unsigned)time(NULL));
    loadData();

    /* socket() -> bind() -> listen() -> accept() loop */
    int server = socket(AF_INET, SOCK_STREAM, 0);
    if (server < 0) { perror("socket"); return 1; }
    int yes = 1;
    setsockopt(server, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof yes);

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof addr);
    addr.sin_family = AF_INET;
    addr.sin_port = htons(PORT);
    addr.sin_addr.s_addr = share ? htonl(INADDR_ANY) : htonl(INADDR_LOOPBACK);

    if (bind(server, (struct sockaddr *)&addr, sizeof addr) < 0) {
        perror("bind (is the server already running?)");
        return 1;
    }
    if (listen(server, 16) < 0) { perror("listen"); return 1; }

    printf("=============================================\n");
    printf("  E-VOTE server running\n");
    printf("  Open:  http://localhost:%d\n", PORT);
    printf("  Admin: http://localhost:%d/admin  (password: %s)\n", PORT, ADMIN_PASSWORD);
    if (share) printf("  Share mode ON: other devices use http://<your-ip>:%d\n", PORT);
    printf("  Loaded %d candidates, %d voters. Press Ctrl+C to stop.\n", candidateCount, voterCount);
    printf("=============================================\n");
    logev("Server started");

    for (;;) {
        int client = accept(server, NULL, NULL);
        if (client < 0) continue;
        handle(client);     /* one request at a time - simple and safe */
        close(client);
    }
}
