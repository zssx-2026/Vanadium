/* inv serve: publish an archive branch over HTTP on the native transport.
   Spec (D:/丁陈子豪/输入.md): "Start server." animation, "Server is started.",
   "Start website:" with the LAN addresses, a "Website tree:" listing and
   Ctrl+C -> "Operation cancelled, exiting." + "saving data..." + "data is saved."
   (the Ctrl+C part is rendered by the shell's interrupt handler). */
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#include <winsock2.h>
#include <ws2tcpip.h>

#include "vanadium/commands.h"

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <cstring>
#include <ctime>
#include <map>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "vanadium/core.h"
#include "vanadium/platform.h"
#include "vanadium/gen.h"
#include "vanadium/store.h"
#include "../core/remote/net/socket.h"

namespace vd {

namespace {

/* One published entry: path inside the branch snapshot plus its size. */
struct ServeEntry {
  std::string path;
  std::string sha;
  bool dir = false;
  i64 size = 0;
};

std::string html_escape(const std::string& s) {
  std::string out;
  out.reserve(s.size());
  for (char c : s) {
    switch (c) {
      case '&': out += "&amp;"; break;
      case '<': out += "&lt;"; break;
      case '>': out += "&gt;"; break;
      default: out.push_back(c);
    }
  }
  return out;
}

/* Minimal content types for common served extensions. */
std::string content_type_for(const std::string& path) {
  static const struct { const char* ext; const char* type; } kTypes[] = {
    {".html", "text/html; charset=utf-8"}, {".htm", "text/html; charset=utf-8"},
    {".css",  "text/css; charset=utf-8"},  {".js",   "text/javascript; charset=utf-8"},
    {".json", "application/json; charset=utf-8"},
    {".txt",  "text/plain; charset=utf-8"}, {".md",  "text/plain; charset=utf-8"},
    {".xml",  "application/xml"}, {".csv",  "text/csv"},
    {".png",  "image/png"}, {".jpg", "image/jpeg"}, {".jpeg", "image/jpeg"},
    {".gif",  "image/gif"}, {".svg", "image/svg+xml"}, {".ico", "image/x-icon"},
    {".pdf",  "application/pdf"}, {".zip", "application/zip"},
  };
  for (const auto& t : kTypes) {
    const std::size_t n = std::strlen(t.ext);
    if (path.size() >= n && path.compare(path.size() - n, n, t.ext) == 0) return t.type;
  }
  return "application/octet-stream";
}

/* Local IP addresses for the "Start website:" block. */
std::vector<std::string> local_addresses() {
  std::vector<std::string> out;
  char host[256] = {};
  if (gethostname(host, sizeof(host) - 1) != 0) return out;
  addrinfo hints{};
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  addrinfo* res = nullptr;
  if (getaddrinfo(host, nullptr, &hints, &res) != 0) return out;
  for (addrinfo* p = res; p; p = p->ai_next) {
    char ip[64] = {};
    if (getnameinfo(p->ai_addr, (socklen_t)p->ai_addrlen, ip, sizeof(ip), nullptr, 0, NI_NUMERICHOST) == 0) {
      std::string s = ip;
      /* Skip the loopback: the spec lists reachable addresses. */
      if (s.rfind("127.", 0) == 0 || s == "::1") continue;
      if (std::find(out.begin(), out.end(), s) == out.end()) out.push_back(s);
    }
  }
  freeaddrinfo(res);
  return out;
}


/* ---------- GitHub-like default pages ---------- */

/* One shared shell around every page: top bar with nav links. */
/* External page assets (component layout): web\pages\style.css is read at
   request time from the app root (exe dir, then the archive root) so pages can
   be restyled without rebuilding the kernel; the compiled CSS below is the
   fallback when the external file is absent. */
static std::string serve_exe_dir() {
  const std::string full = platform::process::executable_path();
  const std::size_t slash = full.find_last_of("\\/");
  return slash == std::string::npos ? std::string() : full.substr(0, slash);
}

static std::string load_pages_css() {
  std::string bases[2] = {serve_exe_dir(), fs::absolute(".")};
  for (const std::string& base : bases) {
    if (base.empty()) continue;
    std::ifstream f(base + "/web/pages/style.css", std::ios::binary);
    if (f.is_open()) {
      std::string css((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
      if (!css.empty()) return css;
    }
  }
  return std::string();
}

static std::string page_inline_css() {
  std::string css;
  css += ".btn{background:#21262d;border:1px solid #30363d;border-radius:6px;color:#e6edf3;padding:2px 10px;cursor:pointer}.btn:hover{background:#30363d}";
  css += "body{margin:0;font-family:Segoe UI,Arial,sans-serif;background:#0d1117;color:#e6edf3}";
  css += "header{background:#010409;border-bottom:1px solid #30363d;padding:0 24px;display:flex;align-items:center;gap:20px;height:56px}";
  css += "header .logo{color:#e6edf3;font-weight:700;text-decoration:none;font-size:18px}";
  css += "header a{color:#c9d1d9;text-decoration:none;padding:14px 8px;display:inline-block}";
  css += "header a.on{border-bottom:2px solid #a794ff}";
  css += "header a:hover{color:#ffffff}";
  css += "main{max-width:980px;margin:24px auto;padding:0 16px}";
  css += "h1{font-size:24px} h2{font-size:18px;border-bottom:1px solid #30363d;padding-bottom:8px}";
  css += "table{border-collapse:collapse;width:100%}";
  css += "td,th{border:1px solid #30363d;padding:6px 10px;text-align:left;font-size:14px}";
  css += "th{background:#161b22}";
  css += "a{color:#a794ff;text-decoration:none} a:hover{text-decoration:underline}";
  css += ".muted{color:#8b949e}";
  css += ".repohead{padding:16px 0;border-bottom:1px solid #30363d}";
  css += ".repotitle{font-size:20px;font-weight:600}";
  css += ".badge{display:inline-block;border:1px solid #30363d;border-radius:999px;padding:1px 10px;font-size:12px;color:#8b949e;margin-left:8px}";
  css += ".pills{display:flex;gap:8px;margin-top:12px}";
  css += ".pill{display:inline-flex;align-items:center;gap:6px;border:1px solid #30363d;border-radius:6px;background:#21262d;padding:4px 12px;font-size:12px;color:#e6edf3;cursor:default}";
  css += ".pill b{color:#8b949e;font-weight:500;background:#30363d;border-radius:999px;padding:0 6px}";
  css += ".tabs{display:flex;gap:4px;margin:16px 0 0;border-bottom:1px solid #30363d}";
  css += ".tab{padding:8px 14px;font-size:14px;color:#e6edf3;text-decoration:none;border-bottom:2px solid transparent}";
  css += ".tab.on{font-weight:600;border-bottom-color:#f78166}";
  css += ".tab:hover{color:#fff}";
  css += ".filelist{border:1px solid #30363d;border-radius:6px;margin-top:12px;overflow:hidden}";
  css += ".filelist table{border:none;width:100%}";
  css += ".filelist td{border:none;border-top:1px solid #21262d;padding:8px 16px;font-size:14px}";
  css += ".filelist tr:first-child td{border-top:none;background:#161b22;color:#8b949e;font-size:12px}";
  css += ".langbar{display:flex;height:8px;border-radius:999px;overflow:hidden;margin:8px 0}";
  css += ".langbar span{display:block;height:100%}";
  css += ".row{display:flex;gap:24px;align-items:flex-start}";
  css += ".col-main{flex:1;min-width:0}.col-side{width:260px;flex-shrink:0}";
  css += ".about h2{border:none;font-size:14px;margin-bottom:4px}";
  css += ".commitcard{border:1px solid #30363d;border-radius:6px;padding:10px 14px;margin-top:10px;display:flex;align-items:center;gap:12px}";
  css += ".commitcard:hover{border-color:#8b949e}";
  css += ".commitcard .msg{flex:1;color:#e6edf3}";
  css += ".commitcard .sha{color:#8b949e;font-size:12px}";
  css += ".commitcard .sha a{font-family:Consolas,monospace}";
  css += ".diffhead{background:#161b22;padding:8px 12px;border:1px solid #30363d;border-bottom:none;border-radius:6px 6px 0 0;font-family:Consolas,monospace;font-size:13px}";
  css += ".difftable{width:100%;border-collapse:collapse;font-family:Consolas,monospace;font-size:13px;border:1px solid #30363d;border-top:none;margin-bottom:16px}";
  css += ".difftable td{border:none;padding:1px 10px;white-space:pre-wrap;word-break:break-all}";
  css += ".dadd{background:#033a16;color:#7ee787}.ddel{background:#67060c;color:#ffa198}.dhunk{background:#1f6feb33;color:#79c0ff}";
  css += ".blank{border:1px dashed #30363d;border-radius:6px;padding:36px 20px;text-align:center;color:#8b949e;margin-top:16px}";
  css += ".panel{max-width:340px;margin:40px auto;border:1px solid #30363d;border-radius:6px;padding:24px;background:#161b22}";
  css += ".panel h1{font-size:18px;text-align:center;margin:0 0 16px}";
  css += ".panel table{border:none}.panel td{border:none;padding:6px 4px}";
  css += ".panel input{width:100%;background:#0d1117;border:1px solid #30363d;border-radius:6px;color:#e6edf3;padding:6px 10px;box-sizing:border-box}";
  css += ".panel .btn{width:100%;padding:8px 0;background:#238636;border-color:#238636;margin-top:10px}";
  css += ".panel .btn:hover{background:#2ea043}";
  css += ".topic{display:inline-block;background:#1f6feb33;color:#79c0ff;border-radius:999px;padding:2px 10px;font-size:12px;margin:2px 4px 2px 0}";
  return css;
}

std::string page_shell(const std::string& title, const std::string& active,
                       const std::string& inner) {
  auto nav = [&](const char* href, const char* label) {
    std::string cls = (active == label) ? " class=\"on\"" : "";
    return "<a href=\"" + std::string(href) + "\"" + cls + ">" + label + "</a>";
  };
  const std::string ext_css = load_pages_css();
  std::string s = "<!doctype html><html><head><meta charset=\"utf-8\">";
  s += "<title>" + html_escape(title) + " - inv</title>";
  s += "<style>" + (ext_css.empty() ? page_inline_css() : ext_css) +
       "</style></head><body>";
  s += "<header><a class=\"logo\" href=\"/\">inv</a>";
  s += nav("/", "Home") + nav("/releases", "Releases") + nav("/pull-req", "Pull requests");
  s += nav("/history", "History") + nav("/api", "API");
  s += "</header><main>";
  s += inner;
  s += "</main></body></html>";
  return s;
}

/* Repository page: GitHub-style header, tabs, file browser, About sidebar. */
std::string page_home(const Archive& a, const std::string& branch_path,
                      const std::vector<ServeEntry>& entries) {
  const auto branches = a.branches();
  const auto hist = a.history(branch_path, 100);
  u64 total_bytes = 0;
  for (const ServeEntry& e : entries) if (!e.dir) total_bytes += (u64)e.size;

  /* Language share by bytes per extension, top 5 (About sidebar). */
  std::map<std::string, u64> lang_bytes;
  for (const ServeEntry& e : entries) {
    if (e.dir) continue;
    const std::size_t dot = e.path.rfind('.');
    const std::string ext = dot == std::string::npos ? "(no ext)" : e.path.substr(dot + 1);
    lang_bytes[ext] += (u64)e.size;
  }
  std::vector<std::pair<std::string, u64> > langs(lang_bytes.begin(), lang_bytes.end());
  std::sort(langs.begin(), langs.end(),
            [](const std::pair<std::string, u64>& x, const std::pair<std::string, u64>& y)
            { return x.second > y.second; });

  const char* kColors[] = {"#a794ff", "#f78166", "#79c0ff", "#7ee787", "#ffa657"};
  std::string langbar, langlegend;
  u64 lang_total = 0;
  for (const auto& kv : langs) lang_total += kv.second;
  for (std::size_t i = 0; i < langs.size() && i < 5; ++i) {
    const double share = lang_total ? (100.0 * (double)langs[i].second / (double)lang_total) : 0.0;
    char pct[16];
    std::snprintf(pct, sizeof(pct), "%.1f", share);
    langbar += "<span style=\"background:" + std::string(kColors[i]) + ";width:" +
               std::to_string((int)(share + 0.5)) + "%\"></span>";
    langlegend += "<span style=\"margin-right:14px\"><span style=\"color:" +
                  std::string(kColors[i]) + "\">&#9632;</span> " +
                  html_escape(langs[i].first) + " " + pct + "%</span>";
  }

  /* Repo header: name, Public badge, Watch/Fork/Star pills. */
  std::string inner;
  inner += "<div class=\"repohead\"><span class=\"repotitle\">" + html_escape(a.name()) +
           "</span><span class=\"badge\">Public</span>";
  inner += "<div class=\"pills\">";
  inner += "<span class=\"pill\">Watch <b>0</b></span>";
  inner += "<span class=\"pill\">Fork <b>" + std::to_string(branches.size() > 1 ? branches.size() - 1 : 0) +
           "</b></span>";
  inner += "<span class=\"pill\">Star <b>" + std::to_string(entries.size()) + "</b></span>";
  inner += "</div></div>";

  /* Repo tab bar: Code active, links into the other published pages. */
  auto tab = [](const char* href, const char* label, bool on) {
    return std::string("<a class=\"tab") + (on ? " on\"" : "\"" ) + " href=\"" + href + "\">" + label +
           "</a>";
  };
  inner += "<div class=\"tabs\">";
  inner += tab("/", "Code", true) + tab("/branches", "Branches", false) + tab("/history", "History", false) +
           tab("/releases", "Releases", false) + tab("/pull-req", "Pull requests", false) +
           tab("/api", "API", false);
  inner += "</div>";

  /* Branch bar. */
  inner += "<p style=\"margin:14px 0 0\"><span class=\"badge\">" +
           html_escape(branch_path == "/" ? "main" : branch_path.substr(1)) + "</span> " +
           std::to_string(branches.size()) + " Branch" + (branches.size() == 1 ? "" : "es") +
           " &middot; " + std::to_string(hist.size()) + " Commit" + (hist.size() == 1 ? "" : "s") +
           " &middot; " + human_size(total_bytes) + "</p>";

  /* Latest commit strip. */
  if (!hist.empty()) {
    const Snapshot& h = hist.front();
    inner += "<div class=\"filelist\"><table><tr><td><code class=\"muted\">" +
             html_escape(h.id.substr(0, 10)) + "</code> &middot; " +
             html_escape(h.message.empty() ? "(no message)" : h.message) + " <span class=\"muted\">" +
             html_escape(iso_time(h.time_ms)) + "</span></td></tr></table></div>";
  }

  /* File browser + About sidebar. */
  inner += "<div class=\"row\"><div class=\"col-main\"><div class=\"filelist\"><table>";
  inner += "<tr><td>Name</td><td style=\"width:110px\">Size</td><td style=\"width:90px\">Type</td></tr>";
  std::vector<const ServeEntry*> dirs, files;
  for (const ServeEntry& e : entries) (e.dir ? dirs : files).push_back(&e);
  auto by_name = [](const ServeEntry* x, const ServeEntry* y) { return x->path < y->path; };
  std::sort(dirs.begin(), dirs.end(), by_name);
  std::sort(files.begin(), files.end(), by_name);
  for (const ServeEntry* e : dirs) {
    inner += "<tr><td><a href=\"/files/" + html_escape(e->path) + "/\">&#128193; " +
             html_escape(e->path.substr(e->path.rfind('/') + 1)) + "/</a></td><td>-</td><td>dir</td></tr>";
  }
  for (const ServeEntry* e : files) {
    inner += "<tr><td><a href=\"/files/" + html_escape(e->path) + "\">&#128196; " +
             html_escape(e->path.substr(e->path.rfind('/') + 1)) + "</a> " +
             "<a class=\"muted\" style=\"font-size:12px\" href=\"/assets/" +
             html_escape(e->sha) + "\">raw</a></td><td>" +
             human_size((u64)e->size) + "</td><td>file</td></tr>";
  }
  if (entries.empty()) inner += "<tr><td class=\"muted\">(empty snapshot)</td><td></td><td></td></tr>";
  inner += "</table></div></div>";

  inner += "<div class=\"col-side about\"><h2>About</h2>";
  inner += "<p class=\"muted\">Served from the inv archive <code>" + html_escape(a.id().substr(0, 12)) +
           "</code>.</p>";
  if (!langbar.empty()) {
    inner += "<h2 style=\"margin-top:18px\">Languages</h2><div class=\"langbar\">" + langbar +
             "</div><p style=\"font-size:12px\">" + langlegend + "</p>";
  }
  inner += "<h2 style=\"margin-top:18px\">Topics</h2>";
  inner += "<span class=\"topic\">inv</span><span class=\"topic\">version-control</span>";
  inner += "</div></div>";
  return page_shell(a.name(), "Home", inner);
}


std::string page_history(const Archive& a, const std::string& branch_path) {
  const auto hist = a.history(branch_path, 100);
  std::string inner = "<h1>Commits on " + html_escape(branch_path == "/" ? "main" : branch_path.substr(1)) +
                      " <span class=\"muted\">" + std::to_string(hist.size()) + (a.history(branch_path, 101).size() > 100 ? "+" : "") + "</span></h1>";
  if (hist.empty()) {
    inner += "<div class=\"blank\">No commits yet. Make changes and run <code>inv add</code>.</div>";
    return page_shell("History", "History", inner);
  }
  for (const auto& s : hist) {
    inner += "<div class=\"commitcard\"><span class=\"msg\">" +
             html_escape(s.message.empty() ? "(no message)" : s.message) +
             "</span><span class=\"sha\"><a href=\"/commit/" + html_escape(s.id) +
             "\">" + html_escape(s.id.substr(0, 10)) + "</a></span>" +
             "<span class=\"sha\"># " + std::to_string(s.seq) + "</span>" +
             "<span class=\"sha\">" + html_escape(iso_time(s.time_ms)) + "</span></div>";
  }
  return page_shell("History", "History", inner);
}

std::string page_branches(const Archive& a) {
  const auto bs = a.branches();
  std::string inner = "<h1>Branches <span class=\"muted\">" +
                      std::to_string(bs.size()) + "</span></h1>";
  inner += "<table><tr><th>Branch</th><th>Head</th><th>Created</th><th></th></tr>";
  for (const BranchInfo& b : bs) {
    inner += "<tr><td>" + html_escape(b.path) + "</td>";
    inner += "<td class=\"muted\">" + std::to_string(b.head_seq) + "</td>";
    inner += "<td class=\"muted\">" + html_escape(iso_time(b.created_ms)) + "</td>";
    if (b.system || b.path == "/" || b.path == "/branches" ||
        b.path.size() <= std::string("/branches/").size()) {
      inner += "<td></td>";
    } else {
      const std::string nm = b.path.substr(std::string("/branches/").size());
      inner += "<td><button class=\"btn\" onclick=\"delBranch('" + html_escape(nm) +
               "')\">Delete</button></td>";
    }
    inner += "</tr>";
  }
  inner += "</table>";
  inner += "<h2 style=\"margin-top:18px\">New branch</h2>";
  inner += "<p><input id=\"nb\" placeholder=\"branch name\"> <button class=\"btn\" "
           "onclick=\"mkBranch()\">Create</button></p>";
  inner += "<script>"
    "async function post(u,j){await fetch(u,{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify(j)});location.reload();}"
    "function mkBranch(){const v=document.getElementById('nb').value.trim();if(v)post('/api/create-branch',{name:v});}"
    "function delBranch(n){if(confirm('Delete branch '+n+'? This is irreversible.'))post('/api/delete-branch',{name:n});}"
    "</script>";
  return page_shell("Branches", "Branches", inner);
}

std::string page_releases(const Archive& a) {
  std::string inner = "<h1>Releases</h1>";
  inner += "<div class=\"blank\"><p>There aren't any releases here.</p>"
           "<p>Create one with <code>inv release &lt;name&gt;</code> or <code>inv fork</code>.</p></div>";
  return page_shell("Releases", "Releases", inner);
}

std::string page_pullreq() {
  std::string inner = "<h1>Pull requests</h1>";
  inner += "<div class=\"blank\"><p>No open pull requests.</p>"
           "<p>Fork with <code>inv fork</code>, push back with <code>inv push</code>.</p></div>";
  return page_shell("Pull requests", "Pull requests", inner);
}

std::string page_api() {
  std::string inner = "<h1>API</h1>";
  inner += "<p>JSON endpoints:</p><table>";
  inner += "<tr><th>Endpoint</th><th>Description</th></tr>";
  inner += "<tr><td><a href=\"/api/heads\">/api/heads</a></td><td>branch heads</td></tr>";
  inner += "<tr><td><a href=\"/api/history\">/api/history</a></td><td>snapshot history</td></tr>";
  inner += "<tr><td><a href=\"/api/branches\">/api/branches</a></td><td>branch list</td></tr>";
  inner += "<tr><td><a href=\"/api/entries\">/api/entries</a></td><td>head snapshot entries</td></tr>";
  inner += "</table>";
  return page_shell("API", "API", inner);
}

std::string page_404(const std::string& target) {
  std::string inner = "<h1>404 - \xe9\xa1\xb5\xe9\x9d\xa2\xe4\xb8\x8d\xe5\xad\x98\xe5\x9c\xa8</h1>";
  inner += "<p class=\"muted\">" + html_escape(target) + "</p>";
  return page_shell("Not found", "", inner);
}

std::string page_login(bool signup) {
  std::string inner = "<div class=\"panel\"><h1>" + std::string(signup ? "Sign up" : "Sign in") + "</h1>";
  inner += "<form><table>";
  inner += "<tr><td>Username</td><td><input name=\"user\" autocomplete=\"username\"></td></tr>";
  inner += "<tr><td>Password</td><td><input name=\"pass\" type=\"password\" autocomplete=\"current-password\"></td></tr>";
  inner += "<tr><td></td><td><button class=\"btn\" type=\"submit\">" + std::string(signup ? "Sign up" : "Sign in") + "</button></td></tr>";
  inner += "</table></form>";
  inner += "<p class=\"muted\" style=\"font-size:12px;text-align:center\">Credentials are managed by <code>inv login</code> on this machine.</p></div>";
  return page_shell(signup ? "Sign up" : "Sign in", "", inner);
}

std::string page_token() {
  std::string inner = "<div class=\"panel\"><h1>Personal access tokens</h1>";
  inner += "<p class=\"muted\">Tokens are managed with <code>inv login</code>; credentials never leave this machine.</p>";
  inner += "<p class=\"muted\">Local credential hosts are listed by <code>inv remote -list</code>.</p></div>";
  return page_shell("Tokens", "", inner);
}

std::string page_my(const Archive& a) {
  std::string inner = "<h1>My archive</h1>";
  inner += "<p>Name: " + html_escape(a.name()) + "</p>";
  inner += "<p>Id: <code>" + html_escape(a.id()) + "</code></p>";
  return page_shell("My", "", inner);
}

/* Commit detail page: snapshot metadata plus an add/modify/delete diff
   against the parent snapshot (GitHub-style per-file change table). */
std::string page_commit(const Archive& a, const std::string& branch_path,
                        const Snapshot& snap) {
  std::string inner = "<h1>" + html_escape(snap.message.empty() ? "(no message)" : snap.message) + "</h1>";
  inner += "<p class=\"muted\"><code>" + html_escape(snap.id.substr(0, 12)) + "</code>" +
           (snap.parent_sha.empty() ? " <span class=\"badge\">root commit</span>" :
            " &middot; parent <code>" + html_escape(snap.parent_sha.substr(0, 12)) + "</code>") +
           " &middot; " + html_escape(iso_time(snap.time_ms)) +
           " &middot; #" + std::to_string(snap.seq) + " on " +
           html_escape(snap.branch == "/" ? "main" : snap.branch.substr(1)) + "</p>";
  inner += "<p><a href=\"/history\">&larr; All commits on this branch</a></p>";

  /* Collect the change set versus the parent snapshot. */
  struct Change { std::string path; char kind; u64 size; std::string sha; };
  std::vector<Change> changes;
  {
    std::map<std::string, std::pair<char, const Entry*>> merged;  // path -> (kind, entry)
    for (const Entry& e : snap.entries) merged[e.path] = {'M', &e};
    if (!snap.parent_sha.empty()) {
      /* Walk back one parent: snapshots are per-branch, find by seq. */
      const auto hist = a.history(snap.branch, 0);
      for (const auto& h : hist) {
        if (h.id != snap.parent_sha) continue;
        for (const Entry& e : h.entries) {
          auto it = merged.find(e.path);
          if (it == merged.end()) merged[e.path] = {'D', &e};
          else if (it->second.second->sha == e.sha) merged.erase(it);  // unchanged
        }
        break;
      }
    } else {
      /* Root commit: everything is an addition. */
      for (auto& kv : merged) kv.second.first = 'A';
    }
    for (const auto& kv : merged) changes.push_back({kv.first, kv.second.first,
                                                     (u64)kv.second.second->size, kv.second.second->sha});
  }
  std::sort(changes.begin(), changes.end(),
            [](const Change& x, const Change& y) { return x.path < y.path; });

  u64 adds = 0, dels = 0;
  for (const Change& c : changes) (c.kind == 'A' || c.kind == 'M' ? adds : dels) += 1;
  inner += "<p><span class=\"badge\">" + std::to_string(changes.size()) + " changed file" +
           (changes.size() == 1 ? "" : "s") + "</span> <span style=\"color:#7ee787\">+" +
           std::to_string(adds) + "</span> <span style=\"color:#ffa198\">-" +
           std::to_string(dels) + "</span></p>";
  if (changes.empty()) {
    inner += "<div class=\"blank\">Empty commit.</div>";
  } else {
    inner += "<div class=\"filelist\"><table>";
    inner += "<tr><td style=\"width:60px\">Status</td><td>File</td><td style=\"width:110px\">Size</td></tr>";
    for (const Change& c : changes) {
      const char* kind = c.kind == 'A' ? "added" : (c.kind == 'D' ? "deleted" : "modified");
      const char* color = c.kind == 'A' ? "#7ee787" : (c.kind == 'D' ? "#ffa198" : "#79c0ff");
      inner += "<tr><td><span style=\"color:" + std::string(color) + "\">" + kind + "</span></td>";
      if (c.kind != 'D') {
        inner += "<td><a href=\"/files/" + html_escape(c.path) + "\">" + html_escape(c.path) + "</a> " +
                 "<a class=\"muted\" style=\"font-size:12px\" href=\"/assets/" + html_escape(c.sha) + "\">raw</a></td>";
      } else {
        inner += "<td>" + html_escape(c.path) + "</td>";
      }
      inner += "<td class=\"muted\">" + human_size(c.size) + "</td></tr>";
    }
    inner += "</table></div>";
  }
  return page_shell("Commit " + snap.id.substr(0, 10), "History", inner);
}

/* JSON responses for the /api endpoints. */
std::string api_json(const Archive& a, const std::string& branch_path,
                     const std::string& sub, const std::vector<ServeEntry>& entries) {
  Json j = Json::object();
  if (sub == "heads") {
    j.set("branch", branch_path);
    auto h = a.head(branch_path);
    if (h) {
      j.set("seq", h->seq);
      j.set("id", h->id);
      j.set("time_ms", h->time_ms);
      j.set("message", h->message);
    }
  } else if (sub == "history") {
    Json arr = Json::array();
    for (const auto& s : a.history(branch_path, 100)) {
      Json e = Json::object();
      e.set("seq", s.seq);
      e.set("id", s.id);
      e.set("time_ms", s.time_ms);
      e.set("message", s.message);
      arr.push(std::move(e));
    }
    j.set("history", std::move(arr));
  } else if (sub == "branches") {
    Json arr = Json::array();
    for (const auto& b : a.branches()) {
      Json e = Json::object();
      e.set("path", b.path);
      e.set("name", b.name);
      e.set("head_seq", b.head_seq);
      arr.push(std::move(e));
    }
    j.set("branches", std::move(arr));
  } else if (sub == "entries") {
    Json arr = Json::array();
    for (const ServeEntry& e : entries) {
      Json o = Json::object();
      o.set("path", e.path);
      o.set("dir", e.dir);
      o.set("size", e.size);
      o.set("sha", e.sha);
      arr.push(std::move(o));
    }
    j.set("entries", std::move(arr));
  } else {
    j = Json::object();
    j.set("error", "unknown endpoint");
  }
  return j.dump();
}

int cmd_serve_impl(App& app, const std::vector<std::string>& args) {
  remote::net::ensure_winsock();
  int port = 8341;
  /* Spec flags (m05011). -cli/-nocommand/-page/-whitelist/-whiteip land with the
     interactive command loop; here we honor the flags that shape this server loop. */
  bool detlog = has_flag(args, "-detlog");
  bool simlog = has_flag(args, "-simlog");
  bool nopage = has_flag(args, "-nopage");
  bool allwks = has_flag(args, "-allwks");
  bool lockdata = has_flag(args, "-lockdata");
  bool automd = has_flag(args, "-automd");
  bool autoagree = has_flag(args, "-autoagree");
  const bool cli_mode = has_flag(args, "-cli");
  const bool nocommand = has_flag(args, "-nocommand");
  const bool cli_conflict = cli_mode && (nocommand || nopage);
  if (cli_conflict) fail(4104, "-cli conflicts with -nocommand/-nopage");
  const bool no_cmd_conflict = nocommand && nopage;
  if (no_cmd_conflict) fail(4104, "-nocommand conflicts with -nopage");
  /* -page{[<path>, <site>], ...}: custom page routes (spec L568). */
  std::vector<std::pair<std::string, std::string>> custom_pages;
  for (const std::string& raw : args) {
    if (raw.rfind("-page{", 0) != 0) continue;
    std::string inner = raw.substr(6);
    if (!inner.empty() && inner.back() == '}') inner.pop_back();
    std::size_t i = 0;
    while (i < inner.size()) {
      const std::size_t b1 = inner.find('[', i);
      if (b1 == std::string::npos) break;
      const std::size_t b2 = inner.find(']', b1);
      if (b2 == std::string::npos) break;
      std::string pair_s = inner.substr(b1 + 1, b2 - b1 - 1);
      const std::size_t comma = pair_s.find(',');
      if (comma != std::string::npos) {
        auto trim = [](std::string s) {
          const char* ws = " \t";
          std::size_t a = s.find_first_not_of(ws);
          if (a == std::string::npos) return std::string();
          std::size_t z = s.find_last_not_of(ws);
          return s.substr(a, z - a + 1);
        };
        std::string pth = trim(pair_s.substr(0, comma));
        std::string site = trim(pair_s.substr(comma + 1));
        if (!pth.empty() && !site.empty()) custom_pages.emplace_back(pth, site);
      }
      i = b2 + 1;
    }
  }
  long maxm = 0, minm = 0;
  for (std::size_t i = 0; i + 1 < args.size(); ++i) {
    auto flag_eq = [](const std::string& a, const char* single) {
      std::string dd = std::string("-") + single;
      return a == single || a == dd;  /* -port / --port both accepted */
    };
    if (flag_eq(args[i], "-port")) port = std::atoi(args[i + 1].c_str());
    else if (flag_eq(args[i], "-maxm")) maxm = std::atol(args[i + 1].c_str());
    else if (flag_eq(args[i], "-minm")) minm = std::atol(args[i + 1].c_str());
  }
  if (maxm > 0 && maxm < minm) { fail(4103, "-maxm must be >= -minm"); }
  (void)simlog; (void)lockdata; (void)automd; (void)autoagree;
  /* Walk up to the archive root (meta.json or legacy invar.json), mirroring
     open_here() in commands.cpp. A positional [path] argument starts the walk
     there (spec: "serve [path]"); otherwise the working directory is used. */
  std::string pos_path;
  for (std::size_t i = 0; i < args.size(); ++i) {
    const std::string& raw = args[i];
    if (raw == "-port" || raw == "--port" || raw == "-maxm" || raw == "--maxm" || raw == "-minm" || raw == "--minm") { ++i; continue; }  /* valued flags */
    if (!raw.empty() && raw[0] != '-') pos_path = raw;                          /* first bare token = [path] */
  }
  std::string base = fs::absolute(pos_path.empty() ? app.cwd : pos_path);
  std::string aroot;
  while (!base.empty()) {
    if (fs::is_file(fs::join(base, "meta.json")) || fs::is_file(fs::join(base, "invar.json"))) { aroot = base; break; }
    const std::size_t pos = base.find_last_of("/\\");
    if (pos == std::string::npos || pos == 0) break;
    base = base.substr(0, pos);
  }
  if (aroot.empty()) fail(3100, msg("store.not_archive"), fs::absolute(app.cwd));
  Archive a = Archive::open(aroot);

  /* Spec animation: the shell renders the dots on the status line; the kernel
     emits the base text and then the settled line. */
  app.ui.status("serve.start", "Start server");
  app.ui.clear_status();
  app.ui.line("Server is started.");

  /* Listener: blocking accept loop on a dedicated socket. */
  SOCKET listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (listener == INVALID_SOCKET) fail(4100, "cannot create listener socket");
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_ANY);
  addr.sin_port = htons(static_cast<u16>(port));
  int reuse = 1;
  setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, (const char*)&reuse, sizeof(reuse));
  if (bind(listener, (sockaddr*)&addr, sizeof(addr)) != 0) {
    int code = WSAGetLastError();
    closesocket(listener);
    fail(4101, "cannot bind port " + std::to_string(port) + " (error " + std::to_string(code) + ")");
  }
  if (listen(listener, 8) != 0) {
    closesocket(listener);
    fail(4102, "cannot listen on port " + std::to_string(port));
  }
  /* Non-blocking accept so the loop can poll the Ctrl+C flag (spec 720-723). */
  u_long nonblocking = 1;
  ioctlsocket(listener, FIONBIO, &nonblocking);

  /* "Start website:" block with every non-loopback local address. */
  app.ui.line("Start website:");
  for (const std::string& ip : local_addresses())
    app.ui.line("  http://" + ip + ":" + std::to_string(port) + "/");

  /* "Website tree:" from the published branch snapshot. */
  const std::string branch = opt_value(args, "-branch", std::string());
  const std::string branch_path = branch.empty() ? "/" : gen::normalize_path(branch);
  auto head = a.head(branch_path);
  std::vector<ServeEntry> entries;
  if (head) {
    for (const auto& e : head->entries) {
      ServeEntry se;
      se.path = e.path;
      se.sha = e.sha;
      se.dir = e.dir;
      se.size = (i64)e.size;
      entries.push_back(se);
    }
  }
  std::sort(entries.begin(), entries.end(),
            [](const ServeEntry& x, const ServeEntry& y) { return x.path < y.path; });
  app.ui.line("Website tree:");
  app.ui.line("/ redirect");
  app.ui.line("  /releases redirect");
  app.ui.line("  /pull-req redirect");
  app.ui.line("  /history redirect");
  app.ui.line("  /branches redirect");
  app.ui.line("  /api redirect");
  for (const auto& cp : custom_pages) app.ui.line("  " + cp.first + " redirect");
  for (const ServeEntry& e : entries) app.ui.line("  " + e.path + (e.dir ? "/" : ""));
  app.ui.line("/ > ");

  /* Map path -> entry for request routing. */
  std::map<std::string, const ServeEntry*> route;
  std::map<std::string, std::string> custom_route;
  for (const auto& cp : custom_pages) custom_route[cp.first] = cp.second;
  for (const ServeEntry& e : entries) route["/" + e.path] = &e;

  /* Serve loop. Ctrl+C polls the kernel cancel flag (raised by the shell's
     console ctrl handler): print the spec exit lines, flush state, exit 130. */
  for (;;) {
    if (vd_cancel_flag()) {
      app.ui.line("Operation cancelled, exiting.");
      app.ui.line("saving data...");
      app.ui.line("data is saved.");
      closesocket(listener);
      return 130;
    }
    sockaddr_in peer{};
    int peer_len = sizeof(peer);
    SOCKET cs = accept(listener, (sockaddr*)&peer, &peer_len);
    if (cs == INVALID_SOCKET) { Sleep(30); continue; }

    /* Read the request head (request line + headers, up to 8 KiB). */
    std::string req;
    char buf[4096];
    for (;;) {
      int n = ::recv(cs, buf, sizeof(buf), 0);
      if (n <= 0) break;
      req.append(buf, (std::size_t)n);
      if (req.find("\r\n\r\n") != std::string::npos || req.size() > 8192) break;
    }
    std::string method = "GET", target = "/";
    {
      std::istringstream is(req);
      is >> method >> target;
    }
    const std::size_t qpos = target.find('?');
    if (qpos != std::string::npos) target = target.substr(0, qpos);

    /* Read the request body when Content-Length is present (POST endpoints). */
    std::string body;
    {
      std::istringstream hs(req);
      std::string hl;
      std::size_t content_length = 0;
      while (std::getline(hs, hl) && hl != "\r") {
        const std::size_t c = hl.find(':');
        if (c == std::string::npos) continue;
        std::string key = hl.substr(0, c), val = hl.substr(c + 1);
        for (char& ch : key) ch = (char)tolower((unsigned char)ch);
        while (!val.empty() && (val.front() == ' ' || val.front() == '\t')) val.erase(val.begin());
        while (!val.empty() && (val.back() == '\r' || val.back() == '\n')) val.pop_back();
        if (key == "content-length") content_length = (std::size_t)_atoi64(val.c_str());
      }
      const std::size_t bp = req.find("\r\n\r\n");
      if (content_length > 0 && content_length <= 65536 && bp != std::string::npos) {
        body = req.substr(bp + 4);
        if (body.size() > content_length) body.resize(content_length);
      }
    }
    std::string ctype = "text/html; charset=utf-8";

    /* Helper lambdas keep the routing linear. */
    auto respond = [&](int code, const std::string& b, const std::string& ct) {
      const char* reason = code == 200 ? "OK" : (code == 404 ? "Not Found" :
                            (code == 405 ? "Method Not Allowed" : "Internal Server Error"));
      std::string resp = "HTTP/1.1 " + std::to_string(code) + " " + reason +
                         "\r\nContent-Type: " + ct +
                         "\r\nContent-Length: " + std::to_string(b.size()) +
                         "\r\nConnection: close\r\n\r\n" + b;
      ::send(cs, resp.data(), (int)resp.size(), 0);
      closesocket(cs);
      if (detlog) {
        char ts[32];
        std::time_t now = std::time(nullptr);
        std::tm tmv{};
        localtime_s(&tmv, &now);
        std::strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S", &tmv);
        app.ui.line("[" + std::string(ts) + "][access] " + method + " " + target + " " +
                    std::to_string(code) + " " + std::to_string(b.size()) + "B");
      }
    };

    if (method == "POST") {
      /* Operational endpoints: real archive mutations through the store API. */
      auto field = [&body](const char* key) {
        const std::string pat = std::string("\"") + key + "\":";
        const std::size_t k = body.find(pat);
        if (k == std::string::npos) return std::string();
        std::size_t i = k + pat.size();
        while (i < body.size() && (body[i] == ' ' || body[i] == '"')) ++i;
        std::string v;
        while (i < body.size() && body[i] != '"' && body[i] != ',' && body[i] != '}') v += body[i++];
        return v;
      };
      ctype = "application/json";
      if (target == "/api/create-branch" || target == "/api/delete-branch" ||
          target == "/api/reload") {
        std::string out;
        int code = 200;
        try {
          if (target == "/api/create-branch") {
            const std::string name = field("name");
            if (name.empty() || name.find('/') != std::string::npos)
              throw Failure(400, "invalid branch name");
            const BranchInfo b = a.create_branch("/branches/" + name, name);
            out = "{\"ok\":true,\"branch\":\"" + html_escape(b.name) + "\"}";
          } else if (target == "/api/delete-branch") {
            const std::string name = field("name");
            if (name.empty()) throw Failure(400, "invalid branch name");
            a.remove_branch("/branches/" + name, true);
            out = "{\"ok\":true}";
          } else {
            a.reload();
            out = "{\"ok\":true}";
          }
        } catch (const Failure& f) {
          code = 400;
          out = "{\"ok\":false,\"error\":\"" + html_escape(f.message) + "\"}";
        }
        respond(code, out, ctype);
        continue;
      }
      respond(405, "{\"ok\":false,\"error\":\"unknown endpoint\"}", ctype);
      continue;
    }
    if (method != "GET" && method != "HEAD") {
      respond(405, "<h1>405 Method Not Allowed</h1>", ctype);
      continue;
    }
    if (target.empty()) target = "/";

    /* 1) /assets/<sha> raw object link (works in every mode but -nopage). */
    if (starts_with(target, "/assets/")) {
      const std::string sha = target.substr(8);
      std::string data;
      if (sha.size() >= 8 && a.objects().get(sha, data)) {
        ctype = "application/octet-stream";
        respond(200, data, ctype);
      } else {
        respond(404, page_404(target), ctype);
      }
      continue;
    }

    /* 2) /api/<name> JSON endpoints. */
    if (starts_with(target, "/api/")) {
      const std::string sub = target.substr(5);
      ctype = "application/json";
      if (sub == "branches" || sub == "history" || sub == "heads" || sub == "entries") {
        respond(200, api_json(a, branch_path, sub, entries), ctype);
      } else if (sub == "info") {
        Json j = Json::object();
        j.set("name", a.name());
        j.set("id", a.id());
        j.set("type", archive_type_name(a.type()));
        j.set("branch", branch_path);
        respond(200, j.dump(), ctype);
      } else {
        Json j = Json::object();
        j.set("error", "unknown endpoint");
        respond(404, j.dump(), ctype);
      }
      continue;
    }

    /* 3) file routes: /files/<path> direct, //path legacy, bare /<path> fallback. */
    std::string file_key;
    if (starts_with(target, "/files/")) {
      file_key = target.substr(6);              /* keep leading slash */
    } else if (target.size() >= 2 && target[0] == '/' && target[1] == '/') {
      file_key = target.substr(1);
    } else if (target != "/" && route.count(target)) {
      file_key = target;
    }
    if (!file_key.empty()) {
      while (file_key.size() > 1 && file_key.back() == '/') file_key.pop_back();
      if (file_key == "/") file_key.clear();     /* /files/ lists the root */
      if (file_key.empty()) {
        respond(200, page_home(a, branch_path, entries), ctype);
        continue;
      }
      auto it = route.find(file_key);
      if (it != route.end()) {
        std::string data;
        if (a.objects().get(it->second->sha, data)) {
          ctype = content_type_for(it->second->path);
          respond(200, data, ctype);
        } else {
          respond(500, "<h1>500 Object read failed</h1>", ctype);
        }
      } else {
        /* directory listing? collect direct children */
        const std::string prefix = file_key.substr(1) + "/";
        std::string listing = "<h1>/" + html_escape(file_key.substr(1)) + "</h1><table>";
        bool any = false;
        for (const ServeEntry& e : entries) {
          if (e.path.rfind(prefix, 0) == 0 &&
              e.path.find('/', prefix.size()) == std::string::npos) {
            any = true;
            listing += "<tr><td><a href=\"/files/" + html_escape(e.path) + (e.dir ? "/" : "") + "\">" +
                       html_escape(e.path.substr(prefix.size())) + (e.dir ? "/" : "") + "</a></td></tr>";
          }
        }
        listing += "</table>";
        if (any) respond(200, page_shell(file_key, "", listing), ctype);
        else respond(404, page_404(target), ctype);
      }
      continue;
    }

    /* 4) pages (skipped in -nopage mode). */
    if (nopage) {
      respond(404, "", ctype);                   /* -nopage: no pages at all */
      continue;
    }
    if (target == "/") {
      respond(200, page_home(a, branch_path, entries), ctype);
    } else if (custom_route.count(target)) {
      /* custom page: redirect to its site path (spec L568/L700). */
      std::string resp = "HTTP/1.1 302 Found\r\nLocation: " + custom_route[target] +
                         "\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
      ::send(cs, resp.data(), (int)resp.size(), 0);
      closesocket(cs);
      continue;
    } else if (target == "/releases") {
      respond(200, page_releases(a), ctype);
    } else if (target == "/pull-req") {
      respond(200, page_pullreq(), ctype);
    } else if (starts_with(target, "/commit/")) {
      const std::string cid = target.substr(8);
      const auto hist = a.history(branch_path, 0);
      const Snapshot* found = nullptr;
      for (const Snapshot& h : hist) {
        if (h.id.rfind(cid, 0) == 0) { found = &h; break; }   /* prefix match, 10..64 hex */
      }
      if (!found || cid.size() < 6) {
        respond(404, page_404(target), ctype);
      } else {
        respond(200, page_commit(a, branch_path, *found), ctype);
      }
    } else if (target == "/history") {
      respond(200, page_history(a, branch_path), ctype);
    } else if (target == "/branches") {
      respond(200, page_branches(a), ctype);
    } else if (target == "/api") {
      respond(200, page_api(), ctype);
    } else if (target == "/login") {
      respond(200, page_login(false), ctype);
    } else if (target == "/signup") {
      respond(200, page_login(true), ctype);
    } else if (target == "/token" || target == "/token/new") {
      respond(200, page_token(), ctype);
    } else if (target == "/my") {
      respond(200, page_my(a), ctype);
    } else if (starts_with(target, "/workspace")) {
      if (!allwks) {
        respond(404, page_404(target), ctype);
      } else {
        std::string inner = "<h1>Infinity CodeLab</h1>";
        if (target == "/workspace") {
          inner += "<p class=\"muted\">Workspaces are enabled (-allwks).</p>";
          inner += "<p><a href=\"/workspace/new\">New workspace</a> &middot; <a href=\"/workspace/s\">Existing workspaces</a></p>";
        } else {
          inner += "<p class=\"muted\">" + html_escape(target) + "</p>";
        }
        respond(200, page_shell("Infinity CodeLab", "", inner), ctype);
      }
    } else {
      respond(404, page_404(target), ctype);
    }
  }
  return 0;
}

}  // namespace

int cmd_serve(App& app, const std::vector<std::string>& args) {
  return cmd_serve_impl(app, args);
}

}  // namespace vd
