#pragma once
/* Multi-host remote adapter: gitee.com / gitcode.com / gitlab.com alongside
   github.com. detect_host() classifies a repo URL into a HostProfile and the
   RemoteClient wrapper translates the GitHub-shaped Github API calls into the
   wire format each host actually speaks (measured 2026-11-29, see host.cpp). */

#include <string>

#include "vanadium/core.h"

namespace vd::remote {

enum class HostFlavor { GitHubCompat, Gitee, GitLab };
enum class AuthStyle { Bearer, PrivateToken, QueryToken };
enum class UploadStyle { UploadUrl, AttachFiles };

struct HostProfile {
  std::string host;        // canonical host, e.g. "gitee.com"
  std::string api_base;    // e.g. "https://gitee.com/api/v5"
  HostFlavor flavor;
  AuthStyle auth;
  UploadStyle upload;
};

/* Classifies a repo URL (https://gitee.com/o/r, git@gitlab.com:o/r.git,
   bare "owner/repo" defaults to github.com). Unknown https hosts are treated
   as GitHub-compatible if they expose /api/v5, else rejected upstream. */
HostProfile detect_host(const std::string& url_or_host);

/* True when the URL points at a host we know how to talk to. */
bool known_host(const std::string& url_or_host);

}  // namespace vd::remote
