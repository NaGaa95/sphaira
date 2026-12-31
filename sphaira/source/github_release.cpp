#include "github_release.hpp"

#include "defines.hpp"
#include "download.hpp"
#include "hasher.hpp"

#include <string_view>
#include <strings.h>
#include <yyjson.h>

namespace sphaira::github {
namespace {

auto GetString(yyjson_val* object, const char* key) -> std::string {
    const auto value = yyjson_get_str(yyjson_obj_get(object, key));
    return value ? value : "";
}

} // namespace

auto ParseRelease(const fs::FsPath& path, const IsAsset& is_asset, Release& out) -> bool {
    auto doc = yyjson_read_file(path, YYJSON_READ_NOFLAG, nullptr, nullptr);
    if (!doc) {
        return false;
    }
    ON_SCOPE_EXIT(yyjson_doc_free(doc));

    const auto root = yyjson_doc_get_root(doc);
    out.version = GetString(root, "tag_name");
    out.notes = GetString(root, "body");

    size_t index, count;
    yyjson_val* asset;
    yyjson_arr_foreach(yyjson_obj_get(root, "assets"), index, count, asset) {
        if (is_asset(GetString(asset, "name"))) {
            constexpr std::string_view sha256{"sha256:"};
            out.url = GetString(asset, "browser_download_url");
            if (const auto digest = GetString(asset, "digest"); digest.starts_with(sha256)) {
                out.sha256 = digest.substr(sha256.length());
            }
            break;
        }
    }

    return !out.version.empty() && !out.url.empty();
}

Result DownloadRelease(ui::ProgressBox* pbox, fs::Fs* fs, const Release& release, const fs::FsPath& path) {
    const auto result = curl::Api().ToFile(
        curl::Url{release.url},
        curl::Path{path},
        curl::OnProgress{pbox->OnDownloadProgressCallback()}
    );
    R_TRY(pbox->ShouldExitResult());
    R_UNLESS(result.success, Result_GithubFailedToDownload);

    if (!release.sha256.empty()) {
        std::string hash;
        R_TRY(hash::Hash(pbox, hash::Type::Sha256, fs, path, hash));
        R_UNLESS(!strcasecmp(hash.c_str(), release.sha256.c_str()), Result_GithubInvalidFile);
    }
    R_SUCCEED();
}

} // namespace sphaira::github
