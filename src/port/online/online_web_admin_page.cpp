// PORT-ONLY (checkpoint 134web1): the web admin's one page (online_web_admin.hpp, research/ONLINE_DEPLOY.md §14).
// Self-contained: the CSS and the script are inline (a per-response nonce in the Content-Security-Policy admits them),
// nothing is loaded from elsewhere. Every value from the server goes in with textContent (never as HTML).
#include "online_web_admin.hpp"

namespace omega::online {

namespace {

// Split in pieces: MSVC caps one string literal at 16 KB.
constexpr const char* kHead = R"HTML(<!doctype html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>omega_server admin</title>
<style nonce="{{NONCE}}">
:root{--bg:#f6f7f9;--panel:#fff;--ink:#1b1f24;--mute:#5d6673;--line:#dde1e6;--accent:#1f6feb;--warn:#b54708;--bad:#c4302b;--ok:#1a7f37;--chip:#eef1f5}
@media (prefers-color-scheme:dark){:root{--bg:#0f1216;--panel:#171b21;--ink:#e6e9ed;--mute:#98a2ae;--line:#2a313a;--accent:#4c8dff;--warn:#e3a008;--bad:#ff6b63;--ok:#3fb950;--chip:#222831}}
*{box-sizing:border-box}
body{margin:0;background:var(--bg);color:var(--ink);font:14px/1.45 system-ui,-apple-system,"Segoe UI",Roboto,sans-serif}
header{display:flex;flex-wrap:wrap;gap:12px;align-items:center;justify-content:space-between;padding:12px 16px;border-bottom:1px solid var(--line);background:var(--panel)}
header h1{font-size:16px;margin:0;font-weight:600}
header .tag{font-size:11px;color:var(--mute);border:1px solid var(--line);border-radius:4px;padding:1px 6px;margin-left:6px}
main{max-width:1280px;margin:0 auto;padding:16px;display:grid;gap:16px}
section{background:var(--panel);border:1px solid var(--line);border-radius:8px;padding:12px 14px;min-width:0}
section h2{font-size:13px;text-transform:uppercase;letter-spacing:.04em;color:var(--mute);margin:0 0 10px;font-weight:600}
.stats{display:grid;grid-template-columns:repeat(auto-fit,minmax(150px,1fr));gap:10px}
.stat{border:1px solid var(--line);border-radius:6px;padding:8px 10px}
.stat b{display:block;font-size:20px;font-weight:600;font-variant-numeric:tabular-nums}
.stat span{color:var(--mute);font-size:12px}
.scroll{overflow-x:auto}
table{border-collapse:collapse;width:100%;font-variant-numeric:tabular-nums}
th,td{text-align:left;padding:6px 8px;border-bottom:1px solid var(--line);vertical-align:top;white-space:nowrap}
th{font-size:12px;color:var(--mute);font-weight:600}
td.wrap{white-space:normal}
.chip{display:inline-block;background:var(--chip);border-radius:4px;padding:0 6px;margin:1px 4px 1px 0;font-size:12px}
.chip.ps2{color:var(--warn)}
.mute{color:var(--mute)}
.empty{color:var(--mute);padding:8px 0}
button{font:inherit;border:1px solid var(--line);background:var(--chip);color:var(--ink);border-radius:5px;padding:3px 9px;cursor:pointer}
button:hover{border-color:var(--accent)}
button.danger{color:var(--bad)}
button.primary{background:var(--accent);border-color:var(--accent);color:#fff}
input,select{font:inherit;border:1px solid var(--line);background:var(--bg);color:var(--ink);border-radius:5px;padding:4px 8px;min-width:0}
textarea{font:inherit;border:1px solid var(--line);background:var(--bg);color:var(--ink);border-radius:5px;padding:6px 8px;width:100%;min-height:92px;resize:vertical}
form.row{display:flex;flex-wrap:wrap;gap:8px;align-items:center;margin:0 0 8px}
form.row input[type=text]{flex:1 1 220px}
.banner{border-radius:6px;padding:8px 12px;background:var(--chip);border-left:4px solid var(--warn)}
.hidden{display:none!important}
#log{font:12px/1.4 ui-monospace,SFMono-Regular,Consolas,monospace;background:var(--bg);border:1px solid var(--line);border-radius:6px;padding:8px;height:320px;overflow:auto;white-space:pre-wrap;word-break:break-word;margin:0}
#toast{position:fixed;right:16px;bottom:16px;max-width:min(520px,calc(100vw - 32px));background:var(--panel);border:1px solid var(--line);border-left:4px solid var(--ok);border-radius:6px;padding:10px 12px;white-space:pre-wrap;box-shadow:0 4px 18px rgba(0,0,0,.18)}
#toast.bad{border-left-color:var(--bad)}
#login{max-width:380px;margin:12vh auto;padding:0 16px}
#login section{display:grid;gap:10px}
#login label{display:grid;gap:4px;font-size:12px;color:var(--mute)}
.two{display:grid;grid-template-columns:repeat(auto-fit,minmax(380px,1fr));gap:16px}
@media (max-width:520px){.two{grid-template-columns:1fr}}
</style>
</head>
)HTML";

constexpr const char* kBody = R"HTML(<body>
<div id="login" class="hidden">
  <section>
    <h2>omega_server admin <span class="mute">(port-only)</span></h2>
    <form id="loginForm" class="row" autocomplete="off">
      <label>Admin account (leave empty to use the admin token)<input id="lname" type="text" maxlength="31" autocomplete="username"></label>
      <label>Password or admin token<input id="lpass" type="password" maxlength="256" autocomplete="current-password" required></label>
      <button class="primary" type="submit">Sign in</button>
    </form>
    <div id="lerr" class="mute"></div>
  </section>
</div>
<div id="app" class="hidden">
<header>
  <div><h1 id="title">omega_server<span class="tag">PORT-ONLY admin</span></h1><div class="mute" id="subtitle"></div></div>
  <div><span class="mute" id="who"></span> <button id="logout" type="button">Sign out</button></div>
</header>
<main>
  <div id="pending" class="banner hidden"></div>
  <section><h2>Server</h2><div class="stats" id="stats"></div><div class="mute" id="memory"></div></section>
  <section><h2>DNAS service</h2><div id="dnasState" class="mute">unavailable</div><div class="row" id="dnasActions"><button type="button" data-dnas="status">Refresh</button> <button type="button" data-dnas="start">Start</button> <button type="button" data-dnas="stop" class="danger">Stop</button> <button type="button" data-dnas="restart" class="danger">Restart</button></div></section>
  <section>
    <h2>Actions</h2>
    <form class="row" id="fAnnounce"><input type="text" id="announceText" maxlength="200" placeholder="Announcement to every player"><button class="primary" type="submit">Announce</button></form>
    <form class="row" id="fBan"><input type="text" id="banName" maxlength="31" placeholder="Account name"><input type="text" id="banDur" maxlength="12" value="1d" size="6" title="30m, 2h, 7d, seconds or perm"><input type="text" id="banReason" maxlength="120" placeholder="Reason (optional)"><button class="danger" type="submit">Ban</button></form>
    <form class="row" id="fStop"><select id="stopKind"><option value="shutdown">Shutdown</option><option value="restart">Restart</option></select><input type="text" id="stopSecs" maxlength="8" value="60" size="6" title="seconds, 5m or now"><input type="text" id="stopReason" maxlength="120" placeholder="Reason shown to players (optional)"><button class="danger" type="submit">Schedule</button><button type="button" id="cancelStop">Cancel pending</button></form>
  </section>
  <section><h2>Policy texts <span class="mute" id="policyVersion"></span></h2>
    <form id="fUsage"><label>Terms of Use<textarea id="usageEdit" maxlength="8192"></textarea></label><button type="submit">Save Terms of Use</button></form>
    <form id="fPrivacy"><label>Privacy policy (empty skips the page)<textarea id="privacyEdit" maxlength="8192"></textarea></label><button type="submit">Save privacy policy</button></form>
    <h2>Announcements</h2><div id="announcementList"></div>
    <form id="fAnnouncement"><label>Add announcement<textarea id="announcementNew" maxlength="2048"></textarea></label><button type="submit">Add</button> <button type="button" id="clearAnnouncements" class="danger">Clear all</button></form>
  </section>
  <section><h2>Players online</h2><div class="scroll"><table id="players"></table></div><div class="mute">Platform: an original-disc session (SCE-RT) shows as PS2; a real PS2 and PCSX2 send the same bytes, so the server cannot tell them apart. A port client older than 134web1 shows as port (unknown).</div></section>
  <section><h2>Accounts</h2>
    <form class="row" id="accountSearch"><input id="accountQuery" type="text" maxlength="64" placeholder="Search account name"><button type="submit">Search</button></form>
    <div class="scroll"><table id="accountTable"></table></div>
    <div class="row"><button id="accountPrev" type="button">Previous</button> <span id="accountPage" class="mute"></span> <button id="accountNext" type="button">Next</button></div>
  </section>
  <section><h2>Open games</h2><div class="scroll"><table id="games"></table></div></section>
  <div class="two">
    <section><h2>Recent results</h2><div class="scroll"><table id="results"></table></div></section>
    <section><h2>Bans</h2><div class="scroll"><table id="bans"></table></div></section>
  </div>
  <section><h2>Log <span class="mute" id="logstate"></span></h2><pre id="log"></pre></section>
</main>
</div>
<div id="toast" class="hidden"></div>
)HTML";

constexpr const char* kScript = R"HTML(<script nonce="{{NONCE}}">
"use strict";
const $ = (id) => document.getElementById(id);
let csrf = null, logAfter = 0, timer = null, logTimer = null, accountPage = 0, accountQuery = "", accountPages = 0;
function el(tag, text, cls) { const e = document.createElement(tag); if (text !== undefined && text !== null) e.textContent = String(text); if (cls) e.className = cls; return e; }
function dur(s) { s = Number(s) || 0; const d = Math.floor(s / 86400), h = Math.floor(s / 3600) % 24, m = Math.floor(s / 60) % 60; return (d ? d + "d " : "") + (d || h ? h + "h " : "") + m + "m " + (s % 60) + "s"; }
function when(t) { return t ? new Date(t * 1000).toLocaleString() : "-"; }
function toast(text, bad) { const t = $("toast"); t.textContent = text; t.className = bad ? "bad" : ""; clearTimeout(toast.h); toast.h = setTimeout(() => t.className = "hidden", 6000); }
async function api(path, form) {
  const opt = { credentials: "same-origin", headers: { "X-Omega-Admin": "1" } };
  if (form) { opt.method = "POST"; opt.headers["Content-Type"] = "application/x-www-form-urlencoded"; if (csrf) opt.headers["X-CSRF-Token"] = csrf; opt.body = new URLSearchParams(form).toString(); }
  let j = {};
  try { const r = await fetch(path, opt); try { j = await r.json(); } catch (e) {} j._status = r.status; } catch (e) { j = { _status: 0, error: "the server does not answer" }; }
  return j;
}
function showLogin(msg) { csrf = null; clearInterval(timer); clearInterval(logTimer); $("app").classList.add("hidden"); $("login").classList.remove("hidden"); $("lerr").textContent = msg || ""; }
function showApp(who) { $("login").classList.add("hidden"); $("app").classList.remove("hidden"); $("who").textContent = "signed in: " + who; refresh(); loadAccounts(); pollLog(); timer = setInterval(refresh, 3000); logTimer = setInterval(pollLog, 2000); }
async function act(form, question) {
  if (question && !confirm(question)) return;
  const j = await api("/api/action", form);
  if (j._status === 401) return showLogin("Your session ended. Sign in again.");
  toast(j.output || j.error || ("HTTP " + j._status), !j.ok);
  if (j.ok && form.action === "policy_announcement" && (form.operation === "del" || form.operation === "clear")) $("announcementList").replaceChildren();
  refresh();
  if (form.action === "ban" || form.action === "unban" || form.action === "delete_account") loadAccounts();
  return j;
}
function table(t, heads, rows, empty) {
  t.replaceChildren();
  if (!rows.length) { const tr = el("tr"); const td = el("td", empty, "empty"); td.colSpan = heads.length; tr.append(td); t.append(tr); return; }
  const h = el("tr"); for (const x of heads) h.append(el("th", x)); t.append(h);
  for (const r of rows) { const tr = el("tr"); for (const c of r) { const td = el("td"); if (c instanceof Node) td.append(c); else td.textContent = c === undefined || c === null ? "" : String(c); tr.append(td); } t.append(tr); }
}
function btn(text, cls, fn) { const b = el("button", text, cls); b.type = "button"; b.addEventListener("click", fn); return b; }
function group(...nodes) { const s = el("span"); for (const n of nodes) { s.append(n, " "); } return s; }
function chip(text) { return el("span", text, "chip" + (String(text).startsWith("PS2") ? " ps2" : "")); }
async function loadAccounts() {
  const requested = accountPage;
  const j = await api("/api/accounts?q=" + encodeURIComponent(accountQuery) + "&page=" + requested + "&limit=25");
  if (j._status === 401) return showLogin("Your session ended. Sign in again.");
  if (j._status !== 200 || requested !== accountPage || j.query !== accountQuery) {
    if (j._status !== 200) $("accountPage").textContent = j.error || ("HTTP " + j._status);
    return;
  }
  accountPages = Math.ceil(j.total / j.limit);
  if (accountPage > 0 && accountPage >= accountPages) { accountPage = Math.max(0, accountPages - 1); return loadAccounts(); }
  table($("accountTable"), ["ID", "Name", "Created", "Status", "Reason", ""], j.accounts.map((a) => [
    a.id, a.name + (a.admin ? " (admin)" : ""), when(a.created),
    a.banned ? (a.ban_until === null ? "Banned permanently" : "Banned until " + when(a.ban_until)) : "Active",
    a.banned ? a.ban_reason : "",
    group(a.banned ? btn("Unban", "", () => act({ action: "unban", name: a.name }, "Unban " + a.name + "?")) :
      btn("Ban", "danger", async () => {
        const duration = prompt("Ban " + a.name + " for how long? (30m, 2h, 7d, or perm)", "1d");
        if (duration === null) return;
        const reason = prompt("Reason for banning " + a.name + " (optional)", "");
        if (reason !== null) act({ action: "ban", name: a.name, duration: duration.trim(), reason });
      }), btn("Delete", "danger", async (event) => {
        const typed = prompt("Delete account " + a.name + " and its stats? This clears contacts and Cell membership. If this account leads a Cell, that Cell is disbanded. Existing recovery backups are retained. Type the exact account name to confirm:");
        if (typed === null) return;
        if (typed !== a.name) { toast("Account name did not match. Nothing deleted.", true); return; }
        const button = event.currentTarget;
        button.disabled = true;
        try { await act({ action: "delete_account", name: a.name, account_id: String(a.id), confirm_name: typed }); }
        finally { button.disabled = false; }
      }))
  ]), "No matching accounts.");
  $("accountPage").textContent = j.total + " matching account(s) | page " + (accountPage + 1) + " of " + Math.max(1, accountPages);
  $("accountPrev").disabled = accountPage === 0;
  $("accountNext").disabled = accountPage + 1 >= accountPages;
}
function syncEditor(area, value) {
  if (area.dataset.serverValue === undefined || area.value === area.dataset.serverValue) area.value = value;
  area.dataset.serverValue = value;
}
function renderPolicy(p) {
  $("policyVersion").textContent = "version " + p.version;
  syncEditor($("usageEdit"), p.usage); syncEditor($("privacyEdit"), p.privacy);
  const list = $("announcementList");
  while (list.children.length > p.announcements.length) list.lastChild.remove();
  p.announcements.forEach((value, i) => {
    let row = list.children[i];
    if (!row) {
      row = el("div");
      const area = el("textarea"); area.maxLength = 2048;
      const save = btn("Save", "", () => act({ action: "policy_announcement", operation: "set", index: i + 1, value: area.value }));
      const remove = btn("Delete", "danger", () => act({ action: "policy_announcement", operation: "del", index: i + 1 }, "Delete announcement " + (i + 1) + "?"));
      row.append(el("div", "Announcement " + (i + 1), "mute"), area, save, " ", remove);
      list.append(row);
    }
    syncEditor(row.querySelector("textarea"), value);
  });
}
function render(s) {
  const v = s.server;
  $("title").firstChild.textContent = v.name + " ";
  $("subtitle").textContent = v.version + " | up " + dur(v.uptime_s) + " | mod_policy " + v.mod_policy + " | cheats " + (v.allow_cheats ? "on" : "off");
  const st = $("stats"); st.replaceChildren();
  const add = (n, l) => { const d = el("div", null, "stat"); d.append(el("b", n), el("span", l)); st.append(d); };
  add(v.logged_in, "players logged in"); add(v.connections.total, "connections (" + v.connections.port + " port, " + v.connections.original + " original)");
  add(v.games, "open games"); add(v.accounts, "accounts (" + v.banned + " banned)"); add(s.stats.results, "finished games kept"); add(v.tick.p99_ms.toFixed(2) + " ms", "loop work p99");
  $("memory").textContent = v.memory ? "process: " + v.memory : "";
  renderPolicy(s.policy);
  $("dnasState").textContent = v.dnas || "unavailable";
  for (const b of $("dnasActions").querySelectorAll("button")) b.disabled = !v.dnas || v.dnas === "unavailable";
  const p = $("pending");
  if (v.pending) { p.textContent = "A " + v.pending.kind + " is scheduled in " + v.pending.seconds_left + " s" + (v.pending.reason ? ": " + v.pending.reason : "") + "."; p.classList.remove("hidden"); }
  else p.classList.add("hidden");
  table($("players"), ["Name", "Platform", "Kind", "Address", "Where", "Game", "Connected", ""],
    s.players.map((x) => [
      x.logged_in ? x.name + (x.admin ? " (admin)" : "") : el("span", "(not logged in)", "mute"),
      group(chip(x.platform), el("span", x.note || (x.os ? "build " + x.build : ""), "mute")),
      x.kind, x.address, x.lobby, x.game || "", dur(x.connected_s) + " ago",
      x.logged_in ? group(
        btn("Message", "", () => { const t = prompt("Private message to " + x.name); if (t) act({ action: "message", name: x.name, text: t }); }),
        btn("Kick", "danger", () => { const r = prompt("Kick " + x.name + ": reason (optional)", ""); if (r !== null) act({ action: "kick", name: x.name, reason: r }); }),
        btn("Ban", "danger", () => { $("banName").value = x.name; $("banReason").focus(); })) : ""]),
    "Nobody is connected.");
  table($("games"), ["World", "Name", "Mission / filter", "Host", "Players", "Age", ""],
    s.games.map((g) => [g.world_id, g.name + (g.password ? " (password)" : ""),
      g.mission === null ? (g.name_fields ? "fields " + g.name_fields.join(" / ") : "-") : g.mission + " / " + g.filter,
      g.host + " (" + g.host_address + ")" + (g.original_host ? " PS2 host" : ""),
      group(...g.players.map((q) => chip(q.name + ": " + q.platform)), el("span", g.players.length + "/" + g.max_players, "mute")),
      dur(g.age_s),
      btn("Close", "danger", () => act({ action: "close", world: g.world_id }, "Close game " + g.world_id + " (" + g.name + ")? Its players go back to the lobby."))]),
    "No open games.");
  table($("results"), ["Ended", "Game", "Host", "Length", "Players"],
    s.results.map((r) => { const c = el("div"); for (const q of r.players) { c.append(el("div", q.name + ": " + q.change)); } return [when(r.ended), r.game_name + " (" + r.why + ")", r.host, dur(r.seconds), c]; }),
    "No finished games yet.");
  table($("bans"), ["Account", "Until", "Reason", ""],
    s.bans.map((b) => [b.name, b.until === null ? "permanent" : when(b.until), b.reason, btn("Unban", "", () => act({ action: "unban", name: b.name }, "Unban " + b.name + "?"))]),
    "No bans.");
}
async function refresh() {
  const s = await api("/api/status");
  if (s._status === 401) return showLogin("Your session ended. Sign in again.");
  if (s._status !== 200) { $("subtitle").textContent = s.error || ("HTTP " + s._status); return; }
  render(s);
}
async function pollLog() {
  const j = await api("/api/log?after=" + logAfter);
  if (j._status !== 200) { $("logstate").textContent = "(not updating)"; return; }
  $("logstate").textContent = "";
  const box = $("log"), atEnd = box.scrollTop + box.clientHeight >= box.scrollHeight - 4;
  for (const l of j.lines) { box.append(l.text + "\n"); logAfter = l.seq; }
  if (j.next > logAfter) logAfter = j.next;
  while (box.childNodes.length > 1500) box.removeChild(box.firstChild);
  if (atEnd) box.scrollTop = box.scrollHeight;
}
$("loginForm").addEventListener("submit", async (e) => {
  e.preventDefault();
  $("lerr").textContent = "Signing in...";
  const j = await api("/api/login", { name: $("lname").value, password: $("lpass").value });
  $("lpass").value = "";
  if (j.ok) { csrf = j.csrf; showApp(j.who); } else $("lerr").textContent = j.error || ("HTTP " + j._status);
});
$("logout").addEventListener("click", async () => { await api("/api/logout", {}); showLogin("Signed out."); });
$("fAnnounce").addEventListener("submit", (e) => { e.preventDefault(); const t = $("announceText").value.trim(); if (t) act({ action: "announce", text: t }, "Send to every player: " + t); $("announceText").value = ""; });
$("fBan").addEventListener("submit", (e) => { e.preventDefault(); const n = $("banName").value.trim(); if (n) act({ action: "ban", name: n, duration: $("banDur").value.trim(), reason: $("banReason").value }, "Ban " + n + " for " + $("banDur").value + "?"); });
$("accountSearch").addEventListener("submit", (e) => { e.preventDefault(); accountQuery = $("accountQuery").value.trim(); accountPage = 0; loadAccounts(); });
$("accountPrev").addEventListener("click", () => { if (accountPage > 0) { --accountPage; loadAccounts(); } });
$("accountNext").addEventListener("click", () => { if (accountPage + 1 < accountPages) { ++accountPage; loadAccounts(); } });
$("fStop").addEventListener("submit", (e) => { e.preventDefault(); const k = $("stopKind").value; act({ action: k, seconds: $("stopSecs").value.trim(), reason: $("stopReason").value }, "Schedule a " + k + " in " + $("stopSecs").value + "? Players are warned."); });
$("cancelStop").addEventListener("click", () => act({ action: "cancel" }));
$("fUsage").addEventListener("submit", (e) => { e.preventDefault(); act({ action: "policy_text", part: "usage", value: $("usageEdit").value }, "Save new Terms of Use? The policy version will increase."); });
$("fPrivacy").addEventListener("submit", (e) => { e.preventDefault(); act({ action: "policy_text", part: "privacy", value: $("privacyEdit").value }, "Save privacy policy? The policy version will increase."); });
$("fAnnouncement").addEventListener("submit", async (e) => { e.preventDefault(); const j = await act({ action: "policy_announcement", operation: "add", value: $("announcementNew").value }); if (j && j.ok) $("announcementNew").value = ""; });
$("clearAnnouncements").addEventListener("click", () => act({ action: "policy_announcement", operation: "clear" }, "Remove all announcements?"));
for (const b of $("dnasActions").querySelectorAll("button")) b.addEventListener("click", () => {
  const op = b.dataset.dnas;
  act({ action: "dnas", operation: op }, op === "status" ? null : op + " the DNAS service?");
});
(async () => { const j = await api("/api/session"); if (j.signed_in) { csrf = j.csrf; showApp(j.who); } else showLogin(j._status === 200 ? "" : (j.error || "")); })();
</script>
</body>
</html>
)HTML";

}  // namespace

std::string WebAdmin::page(std::string_view nonce) {
    std::string out = std::string(kHead) + kBody + kScript;
    const std::string mark = "{{NONCE}}";
    for (std::size_t pos = out.find(mark); pos != std::string::npos; pos = out.find(mark, pos + nonce.size()))
        out.replace(pos, mark.size(), nonce);
    return out;
}

}  // namespace omega::online
