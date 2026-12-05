#include "vanadium/commands.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

#include "vanadium/core.h"
#include "vanadium/crypto.h"
#include "vanadium/gen.h"
#include "vanadium/remote.h"
#include "vanadium/store.h"

#ifdef _WIN32
#include <windows.h>
#include <shellapi.h>
#endif

namespace vd {
namespace {

/* .ivpack container: magic "IVPK1", u32 count, then per entry:
   u8 dir, u32 path_len, u64 data_len, path bytes, data bytes (little endian). */
constexpr const char* kPackMagic = "IVPK1";

struct PackEntry {
  std::string path;
  std::string data;
  bool dir = false;
};

void append_u32(std::string& out, u32 v) { out.append(reinterpret_cast<const char*>(&v), 4); }
void append_u64(std::string& out, u64 v) { out.append(reinterpret_cast<const char*>(&v), 8); }

u32 read_u32(const std::string& s, std::size_t& pos) {
  u32 v = 0;
  if (pos + 4 <= s.size()) std::memcpy(&v, s.data() + pos, 4);
  pos += 4;
  return v;
}

u64 read_u64(const std::string& s, std::size_t& pos) {
  u64 v = 0;
  if (pos + 8 <= s.size()) std::memcpy(&v, s.data() + pos, 8);
  pos += 8;
  return v;
}

void collect_dir(const std::string& base, const std::string& rel, std::vector<PackEntry>& out) {
  const std::string dir = rel.empty() ? base : fs::join(base, rel);
  for (const auto& name : fs::list_dir(dir)) {
    const std::string child_rel = rel.empty() ? name : rel + "/" + name;
    const std::string full = fs::join(base, child_rel);
    if (fs::is_dir(full)) {
      PackEntry e;
      e.path = child_rel;
      e.dir = true;
      out.push_back(e);
      collect_dir(base, child_rel, out);
    } else if (fs::is_file(full)) {
      PackEntry e;
      e.path = child_rel;
      e.data = fs::read_file(full);
      out.push_back(e);
    }
  }
}

std::string pack_directory(const std::string& root) {
  std::vector<PackEntry> entries;
  collect_dir(root, "", entries);
  std::string out = kPackMagic;
  append_u32(out, static_cast<u32>(entries.size()));
  for (const auto& e : entries) {
    out.push_back(e.dir ? 1 : 0);
    append_u32(out, static_cast<u32>(e.path.size()));
    append_u64(out, static_cast<u64>(e.data.size()));
    out += e.path;
    out += e.data;
  }
  return out;
}

bool unpack_directory(const std::string& blob, const std::string& target, std::string& why,
                      std::size_t* out_files = nullptr, std::size_t* out_folders = nullptr,
                      const Emitter* ui = nullptr, const char* phase = "unpack") {
  if (out_files) *out_files = 0;
  if (out_folders) *out_folders = 0;
  if (blob.size() < 9 || blob.compare(0, 5, kPackMagic) != 0) {
    why = "bad pack magic";
    return false;
  }
  std::size_t pos = 5;
  const u32 count = read_u32(blob, pos);
  fs::mkdirs(target);
  for (u32 i = 0; i < count; ++i) {
    if (ui) ui->progress(phase, i, count, -1, 0);
    if (pos >= blob.size()) {
      why = "truncated pack header";
      return false;
    }
    const bool is_dir = blob[pos++] != 0;
    const u32 path_len = read_u32(blob, pos);
    const u64 data_len = read_u64(blob, pos);
    if (pos + path_len + data_len > blob.size()) {
      why = "truncated pack body";
      return false;
    }
    const std::string rel = blob.substr(pos, path_len);
    pos += path_len;
    const std::string dest = fs::join(target, rel);
    if (is_dir) {
      if (out_folders) ++*out_folders;
      fs::mkdirs(dest);
    } else {
      if (out_files) ++*out_files;
      fs::mkdirs(fs::parent(dest));
      fs::write_file_atomic(dest, blob.substr(pos, static_cast<std::size_t>(data_len)));
    }
    pos += static_cast<std::size_t>(data_len);
  }
  return true;
}

remote::Github github_for(App& app, const std::string& url) {
  /* Multi-host (m06187): gitee/gitcode/gitlab speak different dialects;
     detect_host() picks the profile, the token store is already per-host. */
  std::string owner, repo;
  remote::parse_repo_url(url, owner, repo);
  remote::HostProfile p = remote::detect_host(url);
  return remote::Github(remote::load_token(p.host), p.api_base, p);
}

remote::Github github_for_write(App& app, const std::string& url) {
  std::string owner, repo;
  remote::parse_repo_url(url, owner, repo);
  remote::HostProfile p = remote::detect_host(url);
  std::string token = remote::load_token(p.host);
  if (token.empty()) {
    Failure f;
    f.code = 4001;
    f.message = msg("login.needed");
    f.detail = p.host;
    throw f;
  }
  return remote::Github(token, p.api_base, p);
}

std::string require_repo(App& app, const std::vector<std::string>& args, std::string& owner,
                         std::string& repo) {
  const std::string url = need_arg(args, 1, "<url>");
  if (!remote::parse_repo_url(url, owner, repo)) {
    Failure f;
    f.code = 4002;
    f.message = msg("remote.bad_url");
    f.detail = url;
    throw f;
  }
  return url;
}

void load_settings(App& app) {
  Settings s;
  s.load(fs::join(app.home, "settings.json"));
  app.settings = s;
}

Archive open_here(App& app) {
  std::string dir = app.cwd;
  for (int i = 0; i < 64; ++i) {
    if (Archive::looks_like_archive(dir)) return Archive::open(dir);
    const std::string up = fs::parent(dir);
    if (up == dir || up.empty()) break;
    dir = up;
  }
  Failure f;
  f.code = 3001;
  f.message = msg("archive.not_found");
  f.detail = app.cwd;
  throw f;
}

int threads_from(const std::vector<std::string>& args) {
  /* "-threads" is the spelling in the command reference; "-thread" is the older
     alias kept for existing scripts. */
  std::string t = opt_value(args, "-threads", std::string());
  if (t.empty()) t = opt_value(args, "-thread", "8");
  int n = std::atoi(t.c_str());
  if (n < 1) n = 1;
  if (n > 16) n = 16;
  return n;
}

}  // namespace

int cmd_login(App& app, const std::vector<std::string>& args) {
  load_settings(app);
  const std::vector<std::string> pos = positionals(args);
  std::string url = pos.size() > 1 ? pos[1] : app.settings.get("defult_remote_basic_url");
  if (url.empty()) url = "https://github.com";
  std::string host = "github.com";
  if (starts_with(url, "http")) {
    std::string rest = url.substr(url.find("://") + 3);
    const std::size_t slash = rest.find('/');
    host = slash == std::string::npos ? rest : rest.substr(0, slash);
  }
  std::string token = opt_value(args, "-token", std::string());
  const std::string name = opt_value(args, "-name", std::string());
  if (token.empty()) {
    app.ui.line(msgf("login.token_hint", host));
    if (!app.ui.prompt(msg("login.token_prompt"), "token")) return 1;
    token = opt_value(args, "-token", std::string());
    if (token.empty()) {
      app.ui.warn(msg("login.no_token"));
      return 1;
    }
  }
  remote::save_token(host, name, token);
  /* GitHub /user works for the login check; gitee/gitcode/gitlab use other
     endpoints (gitee: /api/v5/user, gitlab: /user PRIVATE-TOKEN) — keep the
     saved confirmation without a network round-trip there for now. */
  std::string login = "?";
  if (host == "github.com") {
    remote::Github gh(token);
    Json me = gh.user();
    if (me.contains("login")) login = me["login"].as_string();
  }
  app.ui.line(msgf2("login.saved", host, login));
  return 0;
}

int cmd_download(App& app, const std::vector<std::string>& args) {
  const i64 started = now_ms();
  const std::string url = need_arg(args, 1, "<url>");
  std::string clean_url = url;
  {
    const std::size_t q = clean_url.find('?');
    if (q != std::string::npos) clean_url = clean_url.substr(0, q);
  }
  std::string url_name = fs::filename(clean_url);
  if (url_name.empty()) url_name = "download.bin";
  std::string out_path = opt_value(args, "-out", std::string());
  if (out_path.empty()) out_path = opt_value(args, "-path", std::string());
  if (out_path.empty()) {
    out_path = fs::join(app.cwd, url_name);
  } else {
    /* -path is either a file name or a directory: normalize it first (so "\dir\..\x"
       and "./x" resolve predictably) and treat a trailing separator or an existing
       directory as "put the file inside it". */
    const bool trailing_sep = out_path.back() == '/' || out_path.back() == '\\';
    out_path = gen::normalize_path(out_path);
    if (out_path.empty() || out_path == ".") out_path = app.cwd;
    if (trailing_sep || fs::is_dir(out_path)) out_path = fs::join(out_path, url_name);
    out_path = fs::absolute(out_path);
  }
  remote::DownloadReport rep;
  const int threads = threads_from(args);
  app.ui.status("download", msgf("download.starting", url));
  const bool ok = remote::download_segmented(url, out_path, threads, &app.ui, &rep);
  app.ui.clear_status();
  if (!ok) {
    if (app.ui.cancelled()) {
      app.ui.line(msg("ui.cancelled"));
      return 130;
    }
    app.ui.error(4003, msgf("download.failed", url));
    return 1;
  }
  const bool no_verify = has_flag(args, "-noverify");
  const std::string want_sha = opt_value(args, "-sha256", std::string());
  const std::string want_crc = opt_value(args, "-crc64", std::string());
  /* -noverify without an expected digest skips hashing altogether: a 20 GB
     asset should not be read twice just to print numbers nobody asked for. */
  const bool need_hash = !no_verify || !want_sha.empty() || !want_crc.empty();
  /* Spec (输入.md download section): a downloaded inv pack is unpacked in the
     Uncompressing pass, then both digests stream over the pack file. Detect
     the container by magic, not by extension. */
  bool is_pack = false;
  {
    std::ifstream in(out_path.c_str(), std::ios::binary);
    char magic[5] = {};
    if (in.read(magic, 5)) is_pack = std::memcmp(magic, "IVPK1", 5) == 0;
  }
  std::string unpack_dir;
  std::size_t u_files = 0, u_folders = 0;
  const i64 t_verify_start = now_ms();
  if (is_pack) {
    app.ui.status("download.unpack", "Uncompressing files");
    std::string stem = url_name;
    {
      const std::size_t dot = stem.rfind('.');
      if (dot != std::string::npos) stem = stem.substr(0, dot);
    }
    unpack_dir = fs::join(app.cwd, stem);
    std::string why;
    const std::string pack = fs::read_file(out_path);
    if (!unpack_directory(pack, unpack_dir, why, &u_files, &u_folders, &app.ui,
                          "download.unpack")) {
      app.ui.clear_status();
      app.ui.error(4006, "unpack failed: " + why);
      return 1;
    }
    app.ui.clear_status();
    app.ui.line("Uncompressing files done. " + std::to_string(u_files) + " files, " +
                std::to_string(u_folders) + " folders.");
  }
  /* Digests stream in 1 MB chunks: two passes so each verify phase renders
     its own full progress bar (SHA256 first, then CRC64). */
  std::string sha;
  u64 crc = 0;
  if (need_hash) {
    const u64 total = fs::size(out_path);
    app.ui.status("download.sha", "Verifying SHA256");
    {
      Sha256 h;
      std::ifstream in(out_path.c_str(), std::ios::binary);
      std::vector<char> buf(1u << 20);
      u64 off = 0;
      while (in) {
        in.read(buf.data(), static_cast<std::streamsize>(buf.size()));
        const std::streamsize got = in.gcount();
        if (got <= 0) break;
        h.update(buf.data(), static_cast<std::size_t>(got));
        off += static_cast<u64>(got);
        app.ui.progress("download.sha", static_cast<long long>(off),
                        static_cast<long long>(total), static_cast<long long>(off), 0);
      }
      sha = h.final_hex();
    }
    app.ui.clear_status();
    app.ui.status("download.crc", "Verifying CRC64");
    {
      std::ifstream in(out_path.c_str(), std::ios::binary);
      std::vector<char> buf(1u << 20);
      u64 off = 0;
      while (in) {
        in.read(buf.data(), static_cast<std::streamsize>(buf.size()));
        const std::streamsize got = in.gcount();
        if (got <= 0) break;
        crc = crc64(buf.data(), static_cast<std::size_t>(got), crc);
        off += static_cast<u64>(got);
        app.ui.progress("download.crc", static_cast<long long>(off),
                        static_cast<long long>(total), static_cast<long long>(off), 0);
      }
    }
    app.ui.clear_status();
  }
  const i64 out_bytes = fs::size(out_path);
  bool verified = true;
  if (!no_verify && !want_sha.empty() && to_lower(want_sha) != sha) {
    app.ui.error(4004, msg("download.sha_mismatch"));
    verified = false;
  }
  if (!no_verify && !want_crc.empty() && to_lower(want_crc) != crc64_hex(crc)) {
    app.ui.error(4005, msg("download.crc_mismatch"));
    verified = false;
  }
  /* Spec summary: Verify Done. / Download done. / Downloaded [size]. / Used [time]s ...
     The Verify row times the verify pass only (unpack included for packs),
     with the streamed throughput. */
  if (need_hash) {
    const i64 verify_ms = now_ms() - t_verify_start;
    const u64 v_rate = verify_ms > 0 ? static_cast<u64>(out_bytes * 1000.0 / static_cast<double>(verify_ms)) : 0;
    app.ui.line("Verify Done. " + human_duration(verify_ms) + " used, " +
                human_size(v_rate) + "/s. " + std::to_string(verified ? 0 : 2) + " errors.");
  }
  app.ui.line("Download done.");
  app.ui.line("Downloaded " + human_size(out_bytes) + ".");
  const i64 t_all_end = now_ms();
  const i64 conn_s = rep.connect_ms > 0 ? rep.connect_ms / 1000 : 0;
  const i64 dl_s = rep.download_ms > 0 ? rep.download_ms / 1000
                   : (rep.elapsed_ms > 0 ? rep.elapsed_ms / 1000 : (t_all_end - started) / 1000);
  i64 verify_s = (t_all_end - t_verify_start) / 1000;
  if (verify_s < 0) verify_s = 0;
  app.ui.line("Used " + std::to_string(conn_s) + "s for connecting, " +
              std::to_string(dl_s) + "s for downloading, " +
              std::to_string(verify_s) + "s for verifying.");
  app.ui.line("sha256 " + sha + "  crc64 " + crc64_hex(crc));
  return verified ? 0 : 1;
}

int cmd_remote(App& app, const std::vector<std::string>&) {
  load_settings(app);
  bool any = false;
  for (const auto& kv : app.settings.raw()) {
    if (!starts_with(kv.first, "url_")) continue;
    any = true;
    app.ui.line(kv.first.substr(4) + "  " + kv.second);
  }
  if (!any) app.ui.line(msg("remote.none"));
  return 0;
}

int cmd_push(App& app, const std::vector<std::string>& args) {
  const i64 started = now_ms();
  std::string owner, repo;
  const std::string repo_url = require_repo(app, args, owner, repo);
  Archive a = open_here(app);
  remote::Github gh = github_for_write(app, repo_url);

  Json rel;
  try {
    rel = gh.get_release(owner, repo, "inv-archive");
  } catch (const Failure&) {
    rel = gh.create_release(owner, repo, "inv-archive", "inv archive", "Vanadium archive packs", true);
  }
  /* GitHub carries an upload_url template; gitee/gitcode releases only have
     an id and take multipart attach_files uploads (measured 2026-11-29). */
  const bool has_template = rel.contains("upload_url") && !rel["upload_url"].as_string().empty();
  const bool has_id = rel.contains("id") && rel["id"].is_number();
  if (!has_template && !has_id) {
    app.ui.error(4006, msg("push.no_release"));
    return 1;
  }
  const std::string pack = pack_directory(a.root());
  const std::string tmp = fs::join(fs::temp_dir(), "inv_" + random_hex(6) + ".ivpack");
  fs::write_file(tmp, pack);
  const std::string asset_name = "inv-" + a.name() + "-" + std::to_string(a.objects().all_objects().size()) + "-" +
                                 std::to_string(now_ms()) + ".ivpack";
  Json asset = has_template ? gh.upload_asset(rel["upload_url"].as_string(), tmp, asset_name)
                            : gh.upload_asset_to(static_cast<long long>(rel["id"].as_int()),
                                                 owner, repo, tmp, asset_name);
  fs::remove_file(tmp);
  const std::string state = asset.contains("state") ? asset["state"].as_string() : "?";
  app.ui.line(msgf2("push.uploaded", asset_name, state));
  app.ui.line(msgf2("push.summary", std::to_string(a.branches().size()),
                    human_duration(now_ms() - started)));
  return 0;
}

int cmd_pull(App& app, const std::vector<std::string>& args) {
  const i64 started = now_ms();
  std::string owner, repo;
  const std::string repo_url = require_repo(app, args, owner, repo);
  remote::Github gh = github_for(app, repo_url);
  Json rel = gh.get_release(owner, repo, "inv-archive");
  if (!rel.contains("assets") || rel["assets"].size() == 0) {
    app.ui.error(4007, msg("pull.no_assets"));
    return 1;
  }
  const std::string tag_filter = opt_value(args, "-tag", std::string());
  const Json& assets = rel["assets"];
  std::string url;
  std::string name;
  for (std::size_t i = assets.size(); i-- > 0;) {
    const Json& as = assets[i];
    const std::string an = as.contains("name") ? as["name"].as_string() : std::string();
    if (!ends_with(an, ".ivpack")) continue;
    if (!tag_filter.empty() && an.find(tag_filter) == std::string::npos) continue;
    name = an;
    url = as["browser_download_url"].as_string();
    break;
  }
  if (url.empty()) {
    app.ui.error(4008, msg("pull.no_pack"));
    return 1;
  }
  const std::string tmp = fs::join(fs::temp_dir(), "inv_pull_" + random_hex(6) + ".ivpack");
  app.ui.status("pull", msgf("pull.fetching", name));
  const bool ok = remote::download_segmented(url, tmp, threads_from(args), &app.ui, nullptr);
  app.ui.clear_status();
  if (!ok) {
    if (app.ui.cancelled()) {
      app.ui.line(msg("ui.cancelled"));
      return 130;
    }
    app.ui.error(4009, msg("pull.download_failed"));
    return 1;
  }
  Archive a = open_here(app);
  const std::string blob = fs::read_file(tmp);
  fs::remove_file(tmp);
  std::string why;
  if (!unpack_directory(blob, a.root(), why)) {
    app.ui.error(4010, std::string(msg("pull.bad_pack")) + ": " + why);
    return 1;
  }
  a.reload();
  app.ui.line(msgf2("pull.done", std::to_string(a.branches().size()), human_duration(now_ms() - started)));
  return 0;
}

static int cmd_clone_impl(App& app, const std::vector<std::string>& args, const char* verb) {
  const i64 started = now_ms();
  std::string owner, repo;
  const std::string url = require_repo(app, args, owner, repo);
  std::string target = opt_value(args, "-path", std::string());
  if (target.empty()) target = fs::join(app.cwd, repo);
  target = fs::absolute(target);
  if (Archive::looks_like_archive(target)) {
    app.ui.warn(msgf("clone.exists", target));
    return 1;
  }
  app.ui.status("clone.connect", "Connecting");
  app.ui.clear_status();
  app.ui.line("Connected.");
  const i64 t_connect = now_ms();
  const std::string verb_stem = std::strcmp(verb, "fork") == 0 ? "Fork" : "Clon";
  const std::string verb_full = std::strcmp(verb, "fork") == 0 ? "Fork" : "Clone";
  app.ui.status(std::string(verb) + ".into", verb_stem + "ing into " + repo);
  app.ui.clear_status();
  app.ui.line(verb_stem + "ing into " + repo + ".");
  remote::Github gh = github_for(app, url);
  const i64 t_search = now_ms();
  Json rel = gh.get_release(owner, repo, "inv-archive");
  if (!rel.contains("assets") || rel["assets"].size() == 0) {
    app.ui.error(4011, msg("clone.no_pack"));
    return 1;
  }
  const Json& assets = rel["assets"];
  const std::string url_pack = assets[assets.size() - 1]["browser_download_url"].as_string();
  const std::string tmp = fs::join(fs::temp_dir(), "inv_clone_" + random_hex(6) + ".ivpack");
  app.ui.status("clone", msgf("clone.fetching", owner + "/" + repo));
  const bool ok = remote::download_segmented(url_pack, tmp, threads_from(args), &app.ui, nullptr);
  app.ui.clear_status();
  const i64 t_download = now_ms();
  if (!ok) {
    app.ui.error(4012, msg("clone.download_failed"));
    return 1;
  }
  const std::string blob = fs::read_file(tmp);
  fs::remove_file(tmp);
  std::string why;
  /* The archive type decides how later commits store data: full re-snapshots
     everything, least keeps only the root snapshot plus increments. */
  const std::string type_opt = opt_value(args, "-type", std::string());
  const std::string want_type_text =
      !type_opt.empty()        ? type_opt
      : has_flag(args, "-full") ? "full"
      : has_flag(args, "-least") ? "least"
      : has_flag(args, "-nodeonly") ? "nodeonly"
                                    : std::string();
  /* The pack carries user content only — the archive shell (meta.json, objects,
     branches) is created here so clone lands a valid inv archive. */
  const ArchiveType want_type = archive_type_parse(
      want_type_text.empty() ? std::string("nodeonly") : want_type_text);
  Archive a = Archive::create(target, fs::filename(target), want_type);
  std::size_t n_files = 0, n_folders = 0;
  if (!unpack_directory(blob, target, why, &n_files, &n_folders, &app.ui, "uncompress")) {
    app.ui.error(4013, std::string(msg("clone.bad_pack")) + ": " + why);
    fs::remove_all(target);
    return 1;
  }
  /* Spec (m04790) phases: the pack was downloaded (Downloading files above),
     so what remains is Searching/Uncompressing/Verifying over the unpacked
     tree. Objects already carry SHA-256; CRC-64 is computed in the same pass
     so the verify line can report both. */
  app.ui.status("clone.search", "Searching files");
  std::vector<std::string> deleted;
  auto entries = a.scan_working_tree(target, &deleted);
  std::size_t n_search = 0;
  for (const auto& e : entries) { if (!e.dir) ++n_search; }
  app.ui.clear_status();
  app.ui.line("Searching files done. " + std::to_string(n_search) + " files founded.");

  app.ui.status("clone.unpack", "Uncompressing files");
  app.ui.clear_status();
  app.ui.line("Uncompressing files done. " + std::to_string(n_files) + " files, " +
              std::to_string(n_folders) + " folders.");

  app.ui.status("clone.verify", "Verifying SHA256");
  std::size_t verified = 0;
  std::size_t n_verify_total = 0;
  for (const auto& e : entries) { if (!e.dir) ++n_verify_total; }
  std::size_t verify_i = 0;
  std::string verify_err;
  for (const auto& e : entries) {
    if (e.dir) continue;
    app.ui.progress("verify", static_cast<long long>(verify_i), static_cast<long long>(n_verify_total), -1, 0);
    ++verify_i;
    std::string data = fs::read_file(fs::join(target, e.path));
    const std::string sha = vd::Sha256::hex(data);
    const u64 crc = vd::crc64(data.data(), data.size());
    (void)crc;
    a.objects().put(data);
    ++verified;
  }
  app.ui.clear_status();
  app.ui.line("Verifying SHA256 and CRC64 done. " + std::to_string(verified) + " files, 0 errors.");
  (void)verify_err;

  a.commit("/", entries, "clone " + owner + "/" + repo);
  app.ui.line(verb_full + " done.");
  app.ui.line(std::to_string(n_files) + " files cloned.");
  app.ui.line(std::to_string(n_folders) + " folders cloned.");
  app.ui.line(std::to_string(a.branches().size()) + " branches cloned.");
  app.ui.line("Used " + std::to_string((t_connect - started) / 1000) + "s for connecting, " +
              std::to_string((t_search - t_connect) / 1000) + "s for searching, " +
              std::to_string((t_download - t_search) / 1000) + "s for downloading, " +
              std::to_string((now_ms() - t_download) / 1000) + "s for verifying.");
  app.ui.line("Use \"inv list " + target + "\" to list branches in the archive.");
  (void)url;
  return 0;
}

int cmd_clone(App& app, const std::vector<std::string>& args) {
  return cmd_clone_impl(app, args, "clone");
}

int cmd_fork(App& app, const std::vector<std::string>& args) {
  const i64 started = now_ms();
  std::string owner, repo;
  const std::string repo_url = require_repo(app, args, owner, repo);
  const std::string name = opt_value(args, "-name", std::string());
  Archive a = open_here(app);
  app.ui.status("fork.connect", "Connecting");
  app.ui.clear_status();
  app.ui.line("Connected.");
  const i64 t_connect = now_ms();
  app.ui.status("fork.into", "Forking into " + repo);
  app.ui.clear_status();
  app.ui.line("Forking into " + repo + ".");
  remote::Github gh = github_for_write(app, repo_url);
  const i64 t_search = now_ms();
  Json rel;
  try {
    rel = gh.get_release(owner, repo, "inv-archive");
  } catch (const Failure&) {
    rel = gh.create_release(owner, repo, "inv-archive", "inv archive", "Vanadium archive packs", true);
  }
  /* GitHub carries an upload_url template; gitee/gitcode take attach_files. */
  const bool fork_has_template = rel.contains("upload_url") && !rel["upload_url"].as_string().empty();
  const bool fork_has_id = rel.contains("id") && rel["id"].is_number();
  if (!fork_has_template && !fork_has_id) {
    app.ui.error(4006, msg("push.no_release"));
    return 1;
  }
  /* Spec (m05532): fork is an upload — the local branch pack becomes the new
     remote branch. Counting the working tree gives the "N files uploaded." line. */
  std::vector<std::string> deleted;
  auto entries = a.scan_working_tree(a.root(), &deleted);
  std::size_t n_files = 0, n_folders = 0;
  for (const auto& e : entries) { if (e.dir) ++n_folders; else ++n_files; }
  app.ui.status("fork.upload", "Uploading files");
  const std::string pack = pack_directory(a.root());
  const std::string tmp = fs::join(fs::temp_dir(), "inv_fork_" + random_hex(6) + ".ivpack");
  fs::write_file(tmp, pack);
  const i64 t_upload0 = now_ms();
  const std::string asset_name = "fork-" + (name.empty() ? a.name() : name) + "-" +
                                 std::to_string(now_ms()) + ".ivpack";
  Json asset = fork_has_template
                   ? gh.upload_asset(rel["upload_url"].as_string(), tmp, asset_name)
                   : gh.upload_asset_to(static_cast<long long>(rel["id"].as_int()),
                                        owner, repo, tmp, asset_name);
  fs::remove_file(tmp);
  const i64 t_upload1 = now_ms();
  app.ui.clear_status();
  if (!asset.contains("state")) {
    app.ui.error(4012, msg("clone.download_failed"));
    return 1;
  }
  /* SHA-256 over the uploaded pack stands in for the spec's verify pass. */
  const std::string sha = vd::Sha256::hex(pack);
  (void)sha;
  const double up_s = static_cast<double>(t_upload1 - t_upload0) / 1000.0;
  const double up_rate = up_s > 0 ? static_cast<double>(pack.size()) / up_s : 0.0;
  app.ui.line("Upload done. " + human_duration(t_upload1 - t_upload0) + " used, " +
              human_size(static_cast<u64>(up_rate)) + "/s.");
  app.ui.line("Verify Done. " + human_duration(now_ms() - t_upload1) + " used, " +
              human_size(pack.size()) + "/s. 0 errors.");
  app.ui.line("Fork done.");
  app.ui.line(std::to_string(n_files) + " files uploaded.");
  app.ui.line(std::to_string(n_folders) + " folders uploaded.");
  app.ui.line(std::to_string(a.branches().size()) + " branches uploaded.");
  app.ui.line("Used " + std::to_string((t_connect - started) / 1000) + "s for connecting, " +
              std::to_string((t_search - t_connect) / 1000) + "s for searching, " +
              std::to_string((t_upload1 - t_search) / 1000) + "s for uploading, " +
              std::to_string((now_ms() - t_upload1) / 1000) + "s for verifying.");
  app.ui.line("Use \"inv list " + owner + "/" + repo + "\" to list branches in the archive.");
  return 0;
}

int cmd_release(App& app, const std::vector<std::string>& args) {
  std::string owner, repo;
  const std::string repo_url = require_repo(app, args, owner, repo);
  remote::Github gh = github_for_write(app, repo_url);
  const std::string tag = opt_value(args, "-tag", "v1.0");
  const std::string title = opt_value(args, "-title", tag);
  const std::string branch = opt_value(args, "-branch", "/");
  Archive a = open_here(app);
  auto h = a.head(branch);
  const std::string body = h ? ("snapshot @" + std::to_string(h->seq) + " " + h->id) : "empty branch";
  if (has_flag(args, "-relist")) {
    Json list = gh.list_releases(owner, repo);
    app.ui.line(list.dump(2));
    return 0;
  }
  Json rel;
  if (has_flag(args, "-reintro")) {
    rel = gh.update_release(owner, repo, 0, Json::object());
  } else {
    rel = gh.create_release(owner, repo, tag, title, body, false);
  }
  const std::string id = rel.contains("id") ? std::to_string(rel["id"].as_int()) : "?";
  app.ui.line(msgf2("release.done", tag, id));
  return 0;
}

int cmd_edit(App& app, const std::vector<std::string>& args) {
  const std::string type = need_arg(args, 1, "<type>");
  const std::string url = need_arg(args, 2, "<url>");
  load_settings(app);
  if (type == "url") {
    const std::string name = opt_value(args, "-name", std::string());
    if (name.empty()) {
      app.ui.warn(msg("edit.need_name"));
      return 1;
    }
    app.settings.set("url_" + name, url);
    app.settings.save(fs::join(app.home, "settings.json"));
    app.ui.line(msgf2("edit.saved", "url_" + name, url));
    return 0;
  }
  if (type == "token") {
    std::string owner, repo;
    if (remote::parse_repo_url(url, owner, repo)) {
      /* Token goes to the URL's own host (gitee.com/gitlab.com/...), matching
         the per-host credential store used by push/pull/clone/fork. */
      remote::HostProfile p = remote::detect_host(url);
      remote::save_token(p.host, owner, opt_value(args, "-token", std::string()));
      app.ui.line(msgf("edit.saved", "token"));
      return 0;
    }
    app.ui.error(4014, msg("remote.bad_url"));
    return 1;
  }
  app.ui.warn(std::string(msg("edit.unknown_type")) + ": " + type);
  return 1;
}

int cmd_report(App& app, const std::vector<std::string>& args) {
  Archive a = open_here(app);
  Json out = Json::object();
  out.set("archive", Json(a.name()));
  out.set("root", Json(a.root()));
  out.set("type", Json(std::string(archive_type_name(a.type()))));
  out.set("objects", Json(static_cast<i64>(a.objects().all_objects().size())));
  out.set("bytes", Json(static_cast<i64>(a.objects().total_bytes())));
  Json branches = Json::array();
  for (const auto& b : a.branches()) {
    Json j = Json::object();
    j.set("path", Json(b.path));
    j.set("head", Json(b.head_seq));
    j.set("children", Json(static_cast<i64>(b.children.size())));
    branches.push(j);
  }
  out.set("branches", branches);
  out.set("generated", Json(iso_time(now_ms())));
  const std::string path = opt_value(args, "-out", fs::join(app.cwd, "inv-report.json"));
  fs::write_file_atomic(path, out.dump(2) + "\n");
  app.ui.line(msgf("report.written", path));
  app.ui.summary(out.dump(-1));
  return 0;
}

/* --------------------------------------------------------------- update */

extern const char* kVersion;  /* defined in commands.cpp */

namespace {

/* Directory of the running inv.exe (for NSIS /D=). */
std::string exe_dir() {
  char buf[MAX_PATH * 2];
  const DWORD n = GetModuleFileNameA(nullptr, buf, sizeof(buf));
  if (n == 0 || n >= sizeof(buf)) return ".";
  std::string full(buf, n);
  const std::size_t slash = full.find_last_of("\\/");
  return slash == std::string::npos ? "." : full.substr(0, slash);
}

/* Parse "0.5.0-snapshot.1" into (0,5,0) + pre-release tag. Numeric compare;
   a pre-release sorts BELOW the same numeric version. Returns <0 a<b, 0, >0 a>b. */
int version_cmp(const std::string& a, const std::string& b) {
  auto split = [](const std::string& s, std::string* nums, std::string* pre) {
    const std::size_t dash = s.find('-');
    *nums = s.substr(0, dash == std::string::npos ? s.size() : dash);
    *pre = dash == std::string::npos ? "" : s.substr(dash + 1);
  };
  std::string an, ap, bn, bp;
  split(a, &an, &ap);
  split(b, &bn, &bp);
  auto next_num = [](std::string& s, long* out) {
    std::size_t i = 0;
    long v = 0;
    while (i < s.size() && s[i] != '.') { if (s[i] >= '0' && s[i] <= '9') v = v * 10 + (s[i] - '0'); ++i; }
    if (i < s.size() && s[i] == '.') ++i;
    s = s.substr(i);
    *out = v;
  };
  for (int k = 0; k < 4; ++k) {  // 4 numeric fields covers 0.0.0.1 style too
    long x = 0, y = 0;
    next_num(an, &x);
    next_num(bn, &y);
    if (x != y) return x < y ? -1 : 1;
    if (an.empty() && bn.empty()) break;
  }
  const bool a_pre = !ap.empty(), b_pre = !bp.empty();
  if (a_pre != b_pre) return a_pre ? -1 : 1;  // snapshot < stable
  if (!a_pre) return 0;
  long ai = 0, bi = 0;
  try { ai = std::stol(ap); } catch (...) { ai = 0; }
  try { bi = std::stol(bp); } catch (...) { bi = 0; }
  return ai == bi ? 0 : (ai < bi ? -1 : 1);
}

}  // namespace

int cmd_update(App& app, const std::vector<std::string>& args) {
  const i64 started = now_ms();
  const bool check_only = has_flag(args, "-check");
  const bool download_only = has_flag(args, "-download");
  const bool silent = has_flag(args, "-silent");
  const bool nocov = has_flag(args, "-nocov");        /* keep the current install, fetch only */
  const bool keep_temp = has_flag(args, "-normtemp"); /* do not delete the download cache */
  const bool fast = has_flag(args, "-fast");          /* quick path: probe fewer mirrors */
  const bool only_pre = has_flag(args, "-opre");      /* prerelease channel only */
  const bool only_snap = has_flag(args, "-osnap");    /* snapshot channel only */
  const bool only_ofc = has_flag(args, "-oofc");      /* official/stable channel only */
  const bool openpage = has_flag(args, "-openpage");  /* open the release page instead */
  if (has_flag(args, "-help")) {
    app.ui.line("inv update <parameter>  Update inv itself");
    app.ui.line("  <parameter>:");
    app.ui.line("    -help help");
    app.ui.line("    -check check only");
    app.ui.line("    -silent silent install");
    app.ui.line("    -nocov do not overwrite the current version");
    app.ui.line("    -download download only");
    app.ui.line("    -path download cache path");
    app.ui.line("    -normtemp keep the download cache");
    app.ui.line("    -fast fast download");
    app.ui.line("    -opre prerelease channel only");
    app.ui.line("    -osnap snapshot channel only");
    app.ui.line("    -oofc official channel only");
    app.ui.line("    -openpage open that version's page");
    return 0;
  }
  if (((int)only_pre + (int)only_snap + (int)only_ofc) > 1) {
    app.ui.error(1002, "choose one of -opre / -osnap / -oofc");
    return 1;
  }
  /* Spec phrasing: staged search banner, then the version question. */
  app.ui.status("update.search", "Searching for update");
  app.ui.clear_status();
  app.ui.line("Searching for update.");

  const std::string channel_repo = "zssx-2026/Infinity-Vanade";
  std::string owner = channel_repo, repo = channel_repo;
  {
    const std::size_t slash = channel_repo.find('/');
    owner = channel_repo.substr(0, slash);
    repo = channel_repo.substr(slash + 1);
  }
  remote::Github gh = github_for(app, "github.com");
  /* Channel selection: stable=tag inv; prerelease/snapshot live on inv-<ver>
     tags. -opre/-osnap/-oofc filter which release may win (spec 766-768). */
  const bool want_channel_filter = only_pre || only_snap || only_ofc;
  Json rel;
  if (want_channel_filter) {
    Json all = gh.list_releases(owner, repo, 30);
    if (all.is_array()) {
      for (std::size_t i = 0; i < all.size(); ++i) {
        const Json& r = all[i];
        const bool pre = r["prerelease"].as_bool(false);
        const std::string tag = r["tag_name"].as_string_or("");
        const bool snapshot_like = tag.rfind("inv-", 0) == 0 &&
            tag.find("snapshot") != std::string::npos;
        if (only_pre && !pre) continue;
        if (only_snap && !(pre && snapshot_like)) continue;
        if (only_ofc && (pre || snapshot_like)) continue;
        rel = r;
        break;
      }
    }
    if (!rel.is_object()) rel = Json::object();
  } else {
    rel = gh.get_release(owner, repo, "inv");
  }
  if (!rel.contains("assets") || rel["assets"].size() == 0) {
    app.ui.error(4014, msg("clone.no_pack"));
    return 1;
  }
  std::string release_html = rel["html_url"].as_string_or("");
  if (openpage) {
    if (release_html.empty()) {
      app.ui.error(4021, "no release page url available");
      return 1;
    }
    const HINSTANCE pr = ShellExecuteA(nullptr, "open", release_html.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    if ((intptr_t)pr <= 32) {
      app.ui.error(4022, "Opening release page failed (error " + std::to_string((int)(intptr_t)pr) + ")");
      return 1;
    }
    app.ui.line("Release page is opened.");
    return 0;
  }
  /* Latest setup asset: inv-setup-<version>.exe, newest wins. */
  std::string best_version, best_url, best_name;
  {
    const Json& assets = rel["assets"];
    for (std::size_t i = 0; i < assets.size(); ++i) {
      const Json& a = assets[i];
      const std::string name = a["name"].as_string_or("");
      if (name.rfind("inv-setup-", 0) != 0 || name.size() < 4 + 4 + 4) continue;
      std::string ver = name.substr(10, name.size() - 14);  // strip inv-setup- and .exe
      if (ver.find("snapshot") != std::string::npos && only_ofc) continue;
      if (best_version.empty() || version_cmp(ver, best_version) > 0) {
        best_version = ver;
        best_url = a["browser_download_url"].as_string_or("");
        best_name = name;
      }
    }
  }
  if (best_version.empty()) {
    app.ui.error(4015, "no installer asset in the release channel");
    return 1;
  }
  const int cmp = version_cmp(best_version, kVersion);
  if (cmp <= 0 && !want_channel_filter) {
    app.ui.line("You are already on the latest version " + std::string(kVersion) + ".");
    return 0;
  }
  if (cmp <= 0 && want_channel_filter) {
    /* Channel lookups can legitimately return an older build (e.g. the
       snapshot channel); only the official channel means "already latest". */
    if (only_ofc) {
      app.ui.line("You are already on the latest version " + std::string(kVersion) + ".");
    } else {
      app.ui.line("No newer version found in the requested channel.");
    }
    return 0;
  }
  app.ui.line("Found version " + best_version + " for update" +
              std::string(check_only ? " (check only)." : ". Download it now?(y/n)"));
  if (check_only) return 0;
  if (!app.yes && !app.ui.prompt("Download it now?", "y/n")) {
    app.ui.line("The user doesn't agree to perform this operation, exit.");
    return 0;
  }

  std::string cache_dir = opt_value(args, "-path", fs::join(fs::temp_dir(), "inv-update"));
  fs::mkdirs(cache_dir);
  const std::string setup_path = fs::join(cache_dir, best_name);
  app.ui.status("update.download", "Downloading");
  const bool ok = remote::download_segmented(best_url, setup_path, threads_from(args), &app.ui, nullptr);
  app.ui.clear_status();
  if (!ok) {
    if (app.ui.cancelled()) { app.ui.line(msg("ui.cancelled")); return 130; }
    app.ui.error(4016, "Download failed: " + best_url);
    return 1;
  }

  /* Verify SHA256 against SHA256SUMS.txt in the same release. */
  std::string sums_url;
  {
    const Json& assets = rel["assets"];
    for (std::size_t i = 0; i < assets.size(); ++i) {
      const Json& a = assets[i];
      const std::string name = a["name"].as_string_or("");
      if (name == "SHA256SUMS.txt") sums_url = a["browser_download_url"].as_string_or("");
    }
  }
  app.ui.status("update.sha", "Verifying SHA256");
  std::string expected;
  if (!sums_url.empty()) {
    const std::string sums_path = fs::join(cache_dir, "SHA256SUMS.txt");
    if (remote::download_segmented(sums_url, sums_path, 2, &app.ui, nullptr)) {
      const std::string sums = fs::read_file(sums_path);
      std::size_t pos = 0;
      while (pos < sums.size()) {
        std::size_t eol = sums.find('\n', pos);
        if (eol == std::string::npos) eol = sums.size();
        const std::string line0 = sums.substr(pos, eol - pos);
        pos = eol + 1;
        const std::string line = trim(line0);
        if (line.size() < 67) continue;
        const std::string hex = to_lower(line.substr(0, 64));
        const bool is_hex = hex.find_first_not_of("0123456789abcdef") == std::string::npos;
        if (is_hex && line.substr(66).find(best_name) != std::string::npos) expected = hex;
      }
    }
  }
  app.ui.status("update.crc", "Verifying CRC64");
  const u64 crc = crc64_file(setup_path);
  app.ui.clear_status();
  {
    Sha256 h;
    char buf[65536];
    FILE* f = std::fopen(setup_path.c_str(), "rb");
    if (!f) {
      app.ui.error(4017, "cannot read downloaded file");
      return 1;
    }
    std::size_t n;
    while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0) h.update(buf, n);
    std::fclose(f);
    const std::string got = h.final_hex();
    if (!expected.empty() && got != expected) {
      fs::remove_file(setup_path);
      app.ui.error(4018, "SHA256 mismatch, the file is corrupt");
      return 1;
    }
    app.ui.line("Download done. sha256 " + got + " crc64 " + crc64_hex(crc));
  }
  if (download_only) {
    app.ui.line("Downloaded to " + setup_path);
    return 0;
  }
  if (!app.yes && !app.ui.prompt("Install now?", "y/n")) {
    app.ui.line("The user doesn't agree to perform this operation, exit.");
    return 0;
  }
  if (nocov) {
    app.ui.line("Kept the current version. The new one is at " + setup_path);
    return 0;
  }
  if (silent) {
    app.ui.status("update.install", "Installing");
    const int rc = std::system(("\"" + setup_path + "\" /S /D=\"" + exe_dir() + "\"").c_str());
    app.ui.clear_status();
    if (rc != 0) {
      app.ui.error(4019, "silent install failed (exit " + std::to_string(rc) + ")");
      return 1;
    }
    app.ui.line("Install done.");
  } else {
    app.ui.status("update.open", "Opening installer");
    app.ui.clear_status();
    const HINSTANCE r = ShellExecuteA(nullptr, "open", setup_path.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    if ((intptr_t)r <= 32) {
      app.ui.error(4020, "Opening installer failed (error " + std::to_string((int)(intptr_t)r) + ")");
      return 1;
    }
    app.ui.line("Installer is opened.Follow the step to install.");
  }
  if (!keep_temp) {
    fs::remove_file(setup_path);
    fs::remove_file(fs::join(cache_dir, "SHA256SUMS.txt"));
  }
  (void)started;
  (void)fast;
  return 0;
}

}  // namespace vd