#include "assets.h"

#include "rc/platform.h"

namespace rv {

bool Assets::Read(const char* path, std::vector<uint8_t>& out) const {
    if (!m_manager || !path) return false;
    AAsset* asset = AAssetManager_open(m_manager, path, AASSET_MODE_BUFFER);
    if (!asset) {
        RC_LOGW("Asset not found: %s", path);
        return false;
    }
    const off_t size = AAsset_getLength(asset);
    if (size < 0) {
        AAsset_close(asset);
        return false;
    }
    out.resize(size_t(size));
    size_t total = 0;
    while (total < out.size()) {
        const int n = AAsset_read(asset, out.data() + total, out.size() - total);
        if (n <= 0) break;
        total += size_t(n);
    }
    AAsset_close(asset);
    return total == out.size();
}

std::string Assets::ReadText(const char* path) const {
    std::vector<uint8_t> data;
    if (!Read(path, data)) return {};
    return std::string(data.begin(), data.end());
}

}  // namespace rv
