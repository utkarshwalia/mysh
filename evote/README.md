# E-VOTE: Online Voting Management System (C)

A small online voting system. The **backend is a web server written in plain C**,
built only on POSIX sockets with no extra libraries. The **frontend** is HTML, CSS and JavaScript pages that run in the browser.

## 1. Set up on a MacBook

1. Install the C compiler, once. Open **Terminal** and run:
   ```bash
   xcode-select --install
   ```
   (If it says "already installed", you're fine.)
2. Get the code: download this repo (green **Code** button → *Download ZIP*) and unzip it.
3. Go into the project folder:
   ```bash
   cd ~/Downloads/mysh-claude-lucid-goldberg-zwstxr/evote
   ```
   (Use your real path. You can type `cd ` and then drag the `evote` folder into Terminal.)
4. Build and run it:
   ```bash
   make
   ```
   ```bash
   ./evote
   ```
5. Open **http://localhost:8080** in Safari or Chrome.
   - Admin page: **http://localhost:8080/admin**. The password is `admin123`.
   - Stop the server with **Ctrl + C**.

Useful extras:
- `./evote share` lets phones and laptops on the **same Wi-Fi** open `http://<your-mac-ip>:8080`.
  To find your Mac's IP address, run `ipconfig getifaddr en0`.
- `make clean-data` deletes every saved voter, vote and log entry, so you can start a fresh demo.
- If you see `bind: Address already in use`, the server is already running in another Terminal window. Close that one first.

## 2. Demo script for the lab (about 3 minutes)

1. Open `/admin` and log in with `admin123`. Add 3 candidates, then click **Start election**.
2. On the Home page, register 2–3 voters. Each one gets a Voter ID: 1001, 1002, and so on.
3. Log in as a voter and cast a vote. Then try to vote again: it is **blocked**.
4. Look at the admin page: the vote count, the ✅ next to the voter and the audit log all update.
5. Click **Close election**, then open `/result` to see the winner, the bar chart and the turnout. Click **Export CSV**.
6. Stop the server and start it again. All the data is still there, because it is saved in `voting_data.txt`.

## 3. Project structure

```
evote/
├── server.c          ← the whole backend (C)
├── Makefile          ← build commands
└── public/           ← the website the server sends to the browser
    ├── index.html    ← home: register + login
    ├── vote.html     ← ballot page
    ├── admin.html    ← admin dashboard
    ├── result.html   ← results page
    ├── app.js        ← shared JS helpers (api(), esc())
    └── style.css     ← styling
voting_data.txt       ← created at runtime: the "database"
audit_log.txt         ← created at runtime: history of every action
```

## 4. How it works (big picture)

```
 Browser (HTML/JS)                         C server (server.c)
 ─────────────────                         ───────────────────
 click "Cast my vote"
   └─ fetch POST /api/vote  ───────────►   accept() the connection
      body: token=..&candidate=2           read request → parse method, path, body
                                           route to api_vote()
                                             check token → which voter?
                                             check election RUNNING, not voted yet
                                             votes++, hasVoted = 1
                                             saveData() → voting_data.txt
                                             logev()    → audit_log.txt
   ◄──────────────── {"ok":true}  ───────  send HTTP response, close()
 show "Your vote has been recorded"
```

The browser and the server use **HTTP**. The browser sends form data
(`key=value&key2=value2`). The server replies with **JSON** such as `{"ok":true}`.

## 5. Walkthrough of `server.c`, section by section

| Section | What it does | C concepts to mention |
|---|---|---|
| `#define` constants | Port 8080, size limits, file names, admin password | Preprocessor macros |
| `enum` | `NOT_STARTED=0, RUNNING=1, CLOSED=2`: the 3 election states | Enumerations |
| `struct Candidate / Voter / Session` | The data model. Global arrays act as the in-memory database | Structures, arrays of structs, `typedef` |
| `Buf` + `buf_add()` | A string that grows with `realloc` as JSON is appended | `malloc/realloc/free`, `vsnprintf`, variadic functions (`...`, `va_list`) |
| `buf_json_str()` | Escapes `"` and `\` so names can't break the JSON | Character handling |
| `hash_pw()` | djb2 hash of salt + password. **Passwords are never stored**, only the hash | Hashing, `unsigned long` |
| `make_token()` | Reads 16 random bytes from `/dev/urandom` → 32-character hex session token | File I/O on a device file, `sprintf("%02x")` |
| `new_session()/find_session()` | Login sessions. The array is reused in a circle, so the oldest session is overwritten | Circular buffer, `%` modulo |
| `logev()` | Adds a timestamped line to `audit_log.txt` | `time`, `strftime`, `fopen("a")` |
| `saveData()/loadData()` | Writes and reads all state as `id\|name\|party\|votes` lines | `fprintf`, `fgets`, `sscanf("%49[^\|]")` scansets |
| `url_decode()/get_param()` | Turns `name=Ravi+Kumar%21` into `Ravi Kumar!` | String parsing, hex conversion |
| `clean_text()` | Removes `\|` and newlines from user input so they can't corrupt the data file | Input validation, `memmove` |
| `respond()/serve_file()` | Builds the HTTP response (status line, headers, body) and sends HTML/CSS/JS files | HTTP protocol, `send()` |
| `require_voter()/require_admin()` | Checks the token before any protected action | Authentication |
| `api_*` functions | One function per feature (register, login, vote, add candidate…) | Modular design |
| `handle()` | Reads the full request (uses `Content-Length`), parses `"POST /api/vote HTTP/1.1"`, then **routes** with an `if/else` chain | Socket `recv()`, `strstr`, `sscanf` |
| `main()` | `loadData()` → `socket()` → `bind()` → `listen()` → endless `accept()` loop | **Socket programming** |

### Data file format (`voting_data.txt`)
```
1                        ← election status (0/1/2)
2                        ← number of candidates
1|Ravi Kumar|Blue Party|0
2|Asha Rao|Independent|1
2                        ← number of voters
1001|Utkarsh|810241427864890422|1     ← id|name|password-hash|hasVoted
1002|Navya|810241427866669302|0
```

### API (what the JS calls)
| Method & path | Data sent | Who |
|---|---|---|
| `GET /api/status` | – | anyone (vote counts are hidden until CLOSED) |
| `POST /api/register` | name, password | anyone |
| `POST /api/login` | id, password → token | voter |
| `POST /api/me`, `/api/vote`, `/api/logout` | token (+ candidate) | voter |
| `POST /api/admin/login` | password → token | admin |
| `POST /api/admin/stats, add, remove, status, reset` | token + fields | admin |
| `GET /api/admin/export?token=…` | – → `results.csv` | admin |

## 6. Rules the system enforces

- **One vote per voter**: `hasVoted` is checked and then set on the server. The JS can't skip this check.
- **Secret ballot**: the log records *"Voter 1001 cast a vote"* but **not** who they voted for.
  No record links a voter to a candidate.
- Candidates can only be added or removed **before** the election starts. You need at least 2 candidates to start.
- Results are hidden from the public until the admin **closes** the election.
- Wrong passwords and failed logins are written to the audit log.
- The server serves only a **fixed list of paths**, so a request like `/../server.c` can't read other files.
- Names are escaped in JSON (on the server) and in HTML (`esc()` in the browser), so a name like `<script>` can't run code.

## 7. Likely viva questions

- **Why is the backend in C?** To show socket programming, file handling, structs and memory management.
  The browser is only the user interface.
- **What is a socket?** One end of a network connection. The server calls `socket` → `bind` (to port 8080) → `listen`, and then `accept` for each browser request.
- **How do you stop double voting?** The server keeps `hasVoted` for each voter, stores it in the file, and checks it before every vote.
- **How are passwords stored?** As a salted hash (djb2). Limitation: djb2 is fast and not secure. Real systems use bcrypt or Argon2.
- **What is a session token?** A random 32-character string the server gives you after login. The browser sends it with every request to prove who you are.
- **Why `|` as a separator?** It makes the file easy to parse with `sscanf("%[^|]")`. `clean_text()` removes `|` from user input.
- **Limitations and future work:** it handles one request at a time (no threads), there is no HTTPS, the admin password is hard-coded, the hash is weak, and it uses fixed-size arrays (max 100 voters and 10 candidates). Possible upgrades: `pthread`s, a real database such as SQLite, and HTTPS.
