#include "vanadium/host.h"

#include <algorithm>

namespace vd::remote {
namespace {

std::string host_of(const std::string& url) {
  /* "https://gitee.com/o/r" | "git@gitee.com:o/r" | "gitee.com:o/r" |
     "gitee.com/o/r" | bare host "gitee.com". */
  std::string s = url;
  const std::size_t scheme = s.find("://");
  if (scheme != std::string::npos) s = s.substr(scheme + 3);
  const std::size_t at = s.find('@');
  if (at != std::string::npos) s = s.substr(at + 1);
  std::size_t end = s.find_first_of("/:");
  if (end == std::string::npos) end = s.size();
  std::string host = s.substr(0, end);
  std::transform(host.begin(), host.end(), host.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return host;
}

}  // namespace

HostProfile detect_host(const std::string& url_or_host) {
  const std::string host = host_of(url_or_host);
  HostProfile p;
  p.host = host;
  if (host == "gitee.com") {
    /* Gitee v5: GitHub-shaped reads, token via query/form field, asset upload
       through POST /releases/{id}/attach_files (no upload_url template). */
    p.api_base = "https://gitee.com/api/v5";
    p.flavor = HostFlavor::Gitee;
    p.auth = AuthStyle::QueryToken;
    p.upload = UploadStyle::AttachFiles;
  } else if (host == "gitcode.com") {
    /* GitCode v5: measured GitHub-compatible release JSON (tag_name/prerelease/
       assets[].browser_download_url); no upload_url — same attach_files path. */
    p.api_base = "https://api.gitcode.com/api/v5";
    p.flavor = HostFlavor::GitHubCompat;
    p.auth = AuthStyle::QueryToken;
    p.upload = UploadStyle::AttachFiles;
  } else if (host == "gitlab.com" || host == "jihulab.com") {
    /* GitLab v4: distinct schema, PRIVATE-TOKEN header, project path must be
       percent-encoded (owner%2Frepo); assets live under assets.links. */
    p.api_base = "https://" + host + "/api/v4";
    p.flavor = HostFlavor::GitLab;
    p.auth = AuthStyle::PrivateToken;
    p.upload = UploadStyle::AttachFiles;
  } else {
    /* github.com and any other host keep the default GitHub wire format. */
    p.api_base = "https://api.github.com";
    p.flavor = HostFlavor::GitHubCompat;
    p.auth = AuthStyle::Bearer;
    p.upload = UploadStyle::UploadUrl;
  }
  return p;
}

bool known_host(const std::string& url_or_host) {
  const std::string host = host_of(url_or_host);
  return host == "github.com" || host == "gitee.com" || host == "gitcode.com" ||
         host == "gitlab.com" || host == "jihulab.com";
}

}  // namespace vd::remote
