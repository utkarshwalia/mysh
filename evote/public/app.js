// Shared helpers used by every page.

const STATUS_TEXT = ["Not started", "Voting open", "Closed"];

// Call the C server. GET when no data, otherwise POST form data.
async function api(path, data) {
  const options = data
    ? {
        method: "POST",
        headers: { "Content-Type": "application/x-www-form-urlencoded" },
        body: new URLSearchParams(data),
      }
    : {};
  try {
    const res = await fetch(path, options);
    return await res.json();
  } catch (e) {
    return { ok: false, error: "Cannot reach the server. Is ./evote running?" };
  }
}

// Make text safe to put inside HTML (prevents HTML/script injection).
function esc(s) {
  return String(s).replace(/[&<>"']/g, (c) => ({
    "&": "&amp;", "<": "&lt;", ">": "&gt;", '"': "&quot;", "'": "&#39;",
  }[c]));
}

// Show a green/red message in an element.
function showMsg(el, text, ok) {
  el.textContent = text;
  el.className = "msg " + (ok ? "ok" : "err");
}

function statusBadge(status) {
  return `<span class="badge s${status}">${STATUS_TEXT[status]}</span>`;
}
