#include <algorithm>
#include <string>
#include <utility>
#include <vector>

#include "vanadium/core.h"
#include "vanadium/host.h"
#include "vanadium/remote.h"

namespace vd::remote {
namespace {

std::string url_encode(const std::string& text) {
  static const char* hex = "0123456789ABCDEF";
  std::string out;
  out.reserve(text.size() * 3);
  for (unsigned char c : text) {
    bool plain = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                 c == '-' || c == '_' || c == '.' || c == '~';
    if (plain) {
      out += static_cast<char>(c);
    } else {
      out += '%';
      out += hex[c >> 4];
      out += hex[c & 0x0f];
    }
  }
  return out;
}

std::string content_type_for(const std::string& path) {
  std::string ext = to_lower(fs::ext(path));
  if (ext == ".json") return "application/json";
  if (ext == ".zip") return "application/zip";
  if (ext == ".gz" || ext == ".tgz") return "application/gzip";
  if (ext == ".txt" || ext == ".md") return "text/plain; charset=utf-8";
  if (ext == ".html" || ext == ".htm") return "text/html; charset=utf-8";
  if (ext == ".sha256" || ext == ".sig") return "text/plain; charset=utf-8";
  return "application/octet-stream";
}

/* PATCH is only used for release edits, so it lives here instead of in the
   public helpers. */
HttpResponse patch_json(const std::string& url, const std::string& token, const Json& body) {
  HttpOptions opt;
  opt.method = "PATCH";
  opt.timeout_ms = 60000;
  opt.headers.emplace_back("Content-Type", "application/json");
  opt.headers.emplace_back("Accept", "application/vnd.github+json");
  opt.headers.emplace_back("X-GitHub-Api-Version", "2022-11-28");
  if (!token.empty()) opt.headers.emplace_back("Authorization", "Bearer " + token);
  opt.body = body.dump();
  HttpResponse resp = request(url, opt);
  if (!resp.ok()) {
    fail(4, "HTTP " + std::to_string(resp.status) + " for " + url,
         trim(resp.body).substr(0, 300));
  }
  return resp;
}

Json parse_or_fail(const HttpResponse& resp, const std::string& what) {
  auto parsed = Json::try_parse(resp.body);
  if (!parsed) {
    fail(6, "invalid JSON in response for " + what,
         trim(resp.body).substr(0, 300));
  }
  return *parsed;
}

}  // namespace

Github::Github(std::string token, std::string api_base)
    : token_(std::move(token)), api_(std::move(api_base)) {
  while (!api_.empty() && api_.back() == '/') api_.pop_back();
}

/* ---- GitLab v4 dialect helpers (measured 2026-11-29) ---- */

/* GitLab identifies the project by the URL-encoded path (owner%2Frepo). */
static std::string gl_project(const std::string& owner, const std::string& name) {
  return url_encode(owner + "/" + name);
}

/* Map a GitLab release object onto the GitHub shape the cmd layer reads:
   tag_name/prerelease(=false)/assets[] (from assets.links) / upload_url empty. */
static Json gl_release_to_github(const Json& j) {
  Json out = Json::object();
  out.set("tag_name", Json(j.contains("tag_name") ? j["tag_name"].as_string() : std::string()));
  out.set("name", Json(j.contains("name") ? j["name"].as_string() : std::string()));
  out.set("body", Json(j.contains("description") ? j["description"].as_string() : std::string()));
  out.set("prerelease", Json(false));
  out.set("draft", Json(false));
  out.set("upload_url", Json(std::string()));
  long long id = j.contains("id") ? j["id"].as_int() : 0;
  out.set("id", Json(id));
  Json assets = Json::array();
  if (j.contains("assets") && j["assets"].contains("links")) {
    const Json& links = j["assets"]["links"];
    for (std::size_t i = 0; i < links.size(); ++i) {
      const Json& l = links[i];
      Json a = Json::object();
      a.set("name", Json(l.contains("name") ? l["name"].as_string() : std::string()));
      a.set("browser_download_url",
            Json(l.contains("url") ? l["url"].as_string() : std::string()));
      a.set("id", Json(l.contains("id") ? l["id"].as_int() : static_cast<i64>(0)));
      assets.push(a);
    }
  }
  out.set("assets", assets);
  return out;
}

static Json parse_or_fail_gl(const HttpResponse& resp, const std::string& what,
                             bool translate) {
  Json j = parse_or_fail(resp, what);
  if (!translate) return j;
  if (j.is_array()) {
    Json arr = Json::array();
    for (std::size_t i = 0; i < j.size(); ++i) arr.push(gl_release_to_github(j[i]));
    return arr;
  }
  return gl_release_to_github(j);
}

Github::Github(std::string token, std::string api_base, HostProfile profile)
    : token_(std::move(token)), api_(std::move(api_base)), profile_(profile) {
  while (!api_.empty() && api_.back() == '/') api_.pop_back();
  /* gitee/gitcode v5 read fine with the GitHub Accept header, but auth rides
     in the access_token query/form field; gitlab uses PRIVATE-TOKEN. */
}


/* Auth plumbing per host dialect. Read paths on gitee/gitcode work anonymous;
   write paths need the token. */
std::string Github::auth_suffix() const {
  if (profile_.auth == AuthStyle::QueryToken && !token_.empty()) {
    return "access_token=" + url_encode(token_);
  }
  return std::string();
}

HttpResponse Github::auth_get(const std::string& url, const std::string& what) {
  std::string full = url;
  std::string q = auth_suffix();
  if (!q.empty()) full += (full.find('?') == std::string::npos ? "?" : "&") + q;
  HttpOptions opt;
  opt.timeout_ms = 60000;
  if (profile_.auth == AuthStyle::PrivateToken && !token_.empty()) {
    opt.headers.emplace_back("PRIVATE-TOKEN", token_);
  }
  HttpResponse resp = request(full, opt);
  if (!resp.ok()) {
    fail(4, "HTTP " + std::to_string(resp.status) + " for " + full,
         trim(resp.body).substr(0, 300));
  }
  return resp;
}

HttpResponse Github::auth_post(const std::string& url, const Json& body) {
  std::string full = url;
  std::string q = auth_suffix();
  if (!q.empty()) full += (full.find('?') == std::string::npos ? "?" : "&") + q;
  if (profile_.auth == AuthStyle::PrivateToken) {
    HttpOptions opt;
    opt.method = "POST";
    opt.timeout_ms = 60000;
    opt.headers.emplace_back("Content-Type", "application/json");
    opt.headers.emplace_back("PRIVATE-TOKEN", token_);
    opt.body = body.dump();
    HttpResponse resp = request(full, opt);
    if (!resp.ok()) {
      fail(5, "HTTP " + std::to_string(resp.status) + " for " + full,
           trim(resp.body).substr(0, 300));
    }
    return resp;
  }
  /* GitHub (Bearer) and gitee/gitcode (token now in the query string). */
  return post_json(full, profile_.auth == AuthStyle::QueryToken ? std::string() : token_, body);
}

HttpResponse Github::auth_patch(const std::string& url, const Json& body) {
  std::string full = url;
  std::string q = auth_suffix();
  if (!q.empty()) full += (full.find('?') == std::string::npos ? "?" : "&") + q;
  if (profile_.auth == AuthStyle::PrivateToken) {
    HttpOptions opt;
    opt.method = "PATCH";
    opt.timeout_ms = 60000;
    opt.headers.emplace_back("Content-Type", "application/json");
    opt.headers.emplace_back("PRIVATE-TOKEN", token_);
    opt.body = body.dump();
    HttpResponse resp = request(full, opt);
    if (!resp.ok()) {
      fail(6, "HTTP " + std::to_string(resp.status) + " for " + full,
           trim(resp.body).substr(0, 300));
    }
    return resp;
  }
  std::string tok = token_;
  if (profile_.auth == AuthStyle::QueryToken) tok.clear();
  HttpOptions opt;
  opt.method = "PATCH";
  opt.timeout_ms = 60000;
  opt.headers.emplace_back("Content-Type", "application/json");
  opt.headers.emplace_back("Accept", "application/vnd.github+json");
  opt.headers.emplace_back("X-GitHub-Api-Version", "2022-11-28");
  if (!tok.empty()) opt.headers.emplace_back("Authorization", "Bearer " + tok);
  opt.body = body.dump();
  HttpResponse resp = request(full, opt);
  if (!resp.ok()) {
    fail(6, "HTTP " + std::to_string(resp.status) + " for " + full,
         trim(resp.body).substr(0, 300));
  }
  return resp;
}

bool Github::auth_del(const std::string& url) {
  std::string full = url;
  std::string q = auth_suffix();
  if (!q.empty()) full += (full.find('?') == std::string::npos ? "?" : "&") + q;
  if (profile_.auth == AuthStyle::PrivateToken) {
    HttpOptions opt;
    opt.method = "DELETE";
    opt.timeout_ms = 60000;
    opt.headers.emplace_back("PRIVATE-TOKEN", token_);
    HttpResponse resp = request(full, opt);
    return resp.ok();
  }
  std::string tok = token_;
  if (profile_.auth == AuthStyle::QueryToken) tok.clear();
  return del(full, tok).ok();
}

/* Normalize whatever the host returned for an asset upload into the
   GitHub-shaped fields the cmd layer reads (name/state/browser_download_url). */
static Json normalize_asset(Json j, const std::string& fallback_name) {
  Json out = Json::object();
  out.set("name", Json(j.contains("name") && j["name"].is_string()
                           ? j["name"].as_string()
                           : fallback_name));
  out.set("state", Json("uploaded"));
  if (j.contains("browser_download_url")) {
    out.set("browser_download_url", Json(j["browser_download_url"].as_string()));
  }
  return out;
}

Json Github::upload_asset_to(long long release_id, const std::string& owner,
                             const std::string& repo, const std::string& path,
                             const std::string& asset_name) {
  std::string name = asset_name.empty() ? fs::filename(path) : asset_name;
  if (profile_.upload == UploadStyle::UploadUrl) {
    /* GitHub classic: fetch the release to get the upload_url template. */
    Json rel = Json::object();
    /* get_release by id is not exposed; the caller passes the template via
       upload_asset(). Fallback: GET /releases/{id}. */
    std::string url = api_ + "/repos/" + url_encode(owner) + "/" + url_encode(repo) +
                      "/releases/" + std::to_string(release_id);
    Json rel_full = parse_or_fail(get(url, token_), "GET release");
    if (!rel_full.contains("upload_url")) fail(7, "release has no upload_url", url);
    return upload_asset(rel_full["upload_url"].as_string(), path, name);
  }
  /* Gitee/gitcode measured path: multipart POST .../releases/{id}/attach_files
     with the file field named "file". */
  std::string url = api_ + "/repos/" + url_encode(owner) + "/" + url_encode(repo) +
                    "/releases/" + std::to_string(release_id) + "/attach_files";
  if (!token_.empty()) {
    url += (url.find('?') == std::string::npos ? "?" : "&");
    url += "access_token=" + url_encode(token_);
  }
  HttpResponse resp = upload_file(url, "", path, content_type_for(path), 600000);
  if (!resp.ok() && resp.status != 201) {
    fail(8, "asset upload returned HTTP " + std::to_string(resp.status),
         trim(resp.body).substr(0, 300));
  }
  auto parsed = Json::try_parse(resp.body);
  if (parsed) return normalize_asset(*parsed, name);
  Json out = Json::object();
  out.set("name", Json(name));
  out.set("state", Json("uploaded"));
  return out;
}

Json Github::user() {
  return parse_or_fail(get(api_ + "/user", token_), "GET /user");
}

Json Github::repo(const std::string& owner, const std::string& name) {
  std::string url = api_ + (profile_.flavor == HostFlavor::GitLab ? "/projects/" + gl_project(owner, name)
                                    : "/repos/" + url_encode(owner) + "/" + url_encode(name));
  return parse_or_fail(get(url, token_), "GET repo");
}

Json Github::list_releases(const std::string& owner, const std::string& name, int per_page) {
  int page_size = per_page <= 0 ? 30 : per_page;
  if (page_size > 100) page_size = 100;
  std::string url = api_ + (profile_.flavor == HostFlavor::GitLab ? "/projects/" + gl_project(owner, name)
                                    : "/repos/" + url_encode(owner) + "/" + url_encode(name)) +
                    "/releases?per_page=" + std::to_string(page_size);
  return parse_or_fail_gl(auth_get(url, "GET releases"), "GET releases", profile_.flavor == HostFlavor::GitLab);
}

Json Github::get_release(const std::string& owner, const std::string& name,
                         const std::string& tag) {
  std::string url = api_ + (profile_.flavor == HostFlavor::GitLab ? "/projects/" + gl_project(owner, name) + "/releases/tags/" + url_encode(tag)
                                    : "/repos/" + url_encode(owner) + "/" + url_encode(name) +
                    "/releases/tags/" + url_encode(tag));
  return parse_or_fail_gl(auth_get(url, "GET release by tag"), "GET release by tag", profile_.flavor == HostFlavor::GitLab);
}

Json Github::create_release(const std::string& owner, const std::string& name,
                            const std::string& tag, const std::string& title,
                            const std::string& body, bool prerelease) {
  Json payload = Json::object();
  payload.set("tag_name", Json(tag));
  payload.set("name", Json(title.empty() ? tag : title));
  payload.set("body", Json(body));
  payload.set("prerelease", Json(prerelease));
  payload.set("draft", Json(false));
  std::string url = api_ + (profile_.flavor == HostFlavor::GitLab ? "/projects/" + gl_project(owner, name) + "/releases"
                                    : "/repos/" + url_encode(owner) + "/" + url_encode(name) + "/releases");
  return parse_or_fail_gl(auth_post(url, payload), "POST release", profile_.flavor == HostFlavor::GitLab);
}

Json Github::update_release(const std::string& owner, const std::string& name, long long id,
                            const Json& patch) {
  if (profile_.flavor == HostFlavor::GitLab) {
    /* GitLab edits releases by tag (PUT), not by numeric id. */
    std::string url = api_ + "/projects/" + gl_project(owner, name) + "/releases/" +
                      url_encode(std::to_string(id));
    return parse_or_fail_gl(auth_patch(url, patch), "PATCH release", true);
  }
  std::string url = api_ + "/repos/" + url_encode(owner) + "/" + url_encode(name) +
                    "/releases/" + std::to_string(id);
  return parse_or_fail(auth_patch(url, patch), "PATCH release");
}

bool Github::delete_release(const std::string& owner, const std::string& name, long long id) {
  std::string url = api_ + "/repos/" + url_encode(owner) + "/" + url_encode(name) +
                    "/releases/" + std::to_string(id);
  return auth_del(url);
}

Json Github::upload_asset(const std::string& upload_url_template, const std::string& path,
                          const std::string& asset_name) {
  std::string url = upload_url_template;
  size_t brace = url.find('{');
  if (brace != std::string::npos) url.resize(brace);
  if (url.empty()) fail(7, "empty upload_url template", upload_url_template);
  std::string name = asset_name.empty() ? fs::filename(path) : asset_name;
  url += (url.find('?') == std::string::npos ? "?" : "&");
  url += "name=" + url_encode(name);

  HttpResponse resp = upload_file(url, token_, path, content_type_for(path), 600000);
  /* GitHub answers 201 Created with the asset object. */
  if (resp.status != 201) {
    fail(8, "asset upload returned HTTP " + std::to_string(resp.status),
         trim(resp.body).substr(0, 300));
  }
  return parse_or_fail(resp, "POST asset");
}

bool Github::delete_asset(const std::string& owner, const std::string& name, long long asset_id) {
  std::string url = api_ + "/repos/" + url_encode(owner) + "/" + url_encode(name) +
                    "/releases/assets/" + std::to_string(asset_id);
  HttpResponse resp = del(url, token_);
  return resp.ok();
}

bool parse_repo_url(const std::string& url, std::string& owner, std::string& repo) {
  std::string text = trim(url);
  std::string path;

  if (starts_with(text, "git@")) {
    size_t colon = text.find(':');
    if (colon == std::string::npos) return false;
    path = text.substr(colon + 1);
  } else if (starts_with(text, "ssh://")) {
    size_t at = text.find('@');
    size_t colon = text.find(':', at == std::string::npos ? 0 : at);
    if (colon == std::string::npos) return false;
    path = text.substr(colon + 1);
  } else if (starts_with(text, "https://") || starts_with(text, "http://")) {
    size_t scheme = text.find("://");
    size_t slash = text.find('/', scheme + 3);
    if (slash == std::string::npos) return false;
    path = text.substr(slash + 1);
  } else {
    /* Bare owner/repo shorthand. */
    path = text;
  }

  size_t query = path.find_first_of("?#");
  if (query != std::string::npos) path.resize(query);

  std::vector<std::string> parts = split(path, '/');
  parts.erase(std::remove_if(parts.begin(), parts.end(),
                             [](const std::string& s) { return s.empty(); }),
              parts.end());
  if (parts.size() < 2) return false;
  owner = parts[0];
  repo = parts[1];
  if (ends_with(to_lower(repo), ".git")) repo.resize(repo.size() - 4);
  if (repo.empty()) return false;
  return true;
}

}  // namespace vd::remote
