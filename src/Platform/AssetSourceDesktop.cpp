#include "../../include/Platform/AssetSource.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <string_view>

namespace fs = std::filesystem;

namespace Modularity::Platform {

namespace {

fs::path PortableAssetRoot();

constexpr std::string_view kProjectFolders[] = {
    "/Assets/", "/Library/", "/Scenes/", "/Scripts/",
    "/Resources/", "/BuildProfiles/", "/ProjectSettings/"
};

fs::path RescueForeignProjectPath(const std::string& raw) {
    const fs::path projectRoot = PortableAssetRoot();
    if (projectRoot.empty() || raw.empty()) return {};

    std::string normalized = raw;
    std::replace(normalized.begin(), normalized.end(), '\\', '/');

    if (!normalized.empty() && normalized.front() != '/' && !fs::path(normalized).is_absolute()) {
        const fs::path candidate = projectRoot / fs::path(normalized);
        std::error_code relEc;
        if (fs::exists(candidate, relEc) && !relEc) return candidate;
    }

    for (std::string_view folder : kProjectFolders) {
        for (size_t at = normalized.find(folder); at != std::string::npos;
             at = normalized.find(folder, at + 1)) {
            const fs::path candidate = projectRoot / fs::path(normalized.substr(at + 1));
            std::error_code ec;
            if (fs::exists(candidate, ec) && !ec) return candidate;
        }
    }
    return {};
}

class DesktopAssetStream final : public AssetStream {
public:
    explicit DesktopAssetStream(std::ifstream stream, int64_t size)
        : mStream(std::move(stream)), mSize(size) {}

    size_t Read(void* dest, size_t bytes) override {
        mStream.read(reinterpret_cast<char*>(dest), static_cast<std::streamsize>(bytes));
        return static_cast<size_t>(mStream.gcount());
    }
    bool Seek(int64_t offset, int whence) override {
        std::ios_base::seekdir dir = std::ios_base::beg;
        if (whence == SEEK_CUR) dir = std::ios_base::cur;
        else if (whence == SEEK_END) dir = std::ios_base::end;
        mStream.clear();
        mStream.seekg(static_cast<std::streamoff>(offset), dir);
        return mStream.good();
    }
    int64_t Tell() const override {
        return const_cast<std::ifstream&>(mStream).tellg();
    }
    int64_t Size() const override { return mSize; }
private:
    std::ifstream mStream;
    int64_t mSize;
};

class DesktopAssetSource final : public AssetSource {
public:
    explicit DesktopAssetSource(fs::path root) : mRoot(std::move(root)) {}

    bool Exists(const std::string& path) const override {
        std::error_code ec;
        return fs::exists(Resolve(path), ec) && !ec;
    }

    std::vector<uint8_t> ReadAll(const std::string& path) const override {
        const fs::path resolved = Resolve(path);
        std::ifstream f(resolved, std::ios::binary | std::ios::ate);
        if (!f) {
            std::cerr << "[AssetSource] ReadAll miss: " << resolved.string() << "\n";
            return {};
        }
        const std::streamsize n = f.tellg();
        if (n <= 0) return {};
        f.seekg(0, std::ios::beg);
        std::vector<uint8_t> buf(static_cast<size_t>(n));
        if (!ReadInTurn(f, buf.data(), n)) {
            std::cerr << "[AssetSource] ReadAll short read: " << resolved.string() << "\n";
            buf.clear();
        }
        return buf;
    }

    std::unique_ptr<AssetStream> Open(const std::string& path) const override {
        const fs::path resolved = Resolve(path);
        std::ifstream f(resolved, std::ios::binary | std::ios::ate);
        if (!f) {
            std::cerr << "[AssetSource] Open miss: " << resolved.string() << "\n";
            return nullptr;
        }
        const int64_t size = f.tellg();
        f.seekg(0, std::ios::beg);
        return std::make_unique<DesktopAssetStream>(std::move(f), size);
    }

private:
    // Scene loading reads textures and bakes from several threads. A hard disk that has to jump
    // between them delivers a fraction of its speed, so big files take turns, a slice at a time:
    // whoever holds the disk usually keeps it, and nobody waits for a whole bake to finish.
    static bool ReadInTurn(std::ifstream& f, uint8_t* to, std::streamsize size) {
        constexpr std::streamsize kSlice = std::streamsize(8) << 20;
        constexpr std::streamsize kSmall = std::streamsize(256) << 10;
        static std::mutex disk;
        for (std::streamsize at = 0; at < size; at += kSlice) {
            std::unique_lock<std::mutex> turn(disk, std::defer_lock);
            if (size > kSmall) turn.lock();
            if (!f.read(reinterpret_cast<char*>(to + at), std::min(kSlice, size - at))) return false;
        }
        return true;
    }

    fs::path Resolve(const std::string& path) const {
        fs::path p(path);
        const fs::path direct = p.is_absolute() ? p : (mRoot / p);
        std::error_code ec;
        if (fs::exists(direct, ec) && !ec) return direct;

        const fs::path rescued = RescueForeignProjectPath(path);
        return rescued.empty() ? direct : rescued;
    }
    fs::path mRoot;
};

std::mutex& portableRootMutex() {
    static std::mutex m;
    return m;
}
fs::path& portableRootStorage() {
    static fs::path root;
    return root;
}
fs::path PortableAssetRoot() {
    std::lock_guard<std::mutex> lock(portableRootMutex());
    return portableRootStorage();
}

std::unique_ptr<AssetSource>& globalSource() {
    static std::unique_ptr<AssetSource> source;
    return source;
}
std::mutex& globalMutex() {
    static std::mutex m;
    return m;
}
// The folder the desktop source was rooted at, kept so ResolveAssetPath() can anchor relative
// paths there too instead of trusting whatever the working directory has become since.
fs::path& desktopRootStorage() {
    static fs::path root;
    return root;
}
fs::path DesktopRoot() {
    std::lock_guard<std::mutex> lock(globalMutex());
    return globalSource() ? desktopRootStorage() : fs::path();
}

} // namespace

AssetSource& GetAssetSource() {
    std::lock_guard<std::mutex> lock(globalMutex());
    auto& src = globalSource();
    if (!src) {
        desktopRootStorage() = fs::current_path();
        src = std::make_unique<DesktopAssetSource>(desktopRootStorage());
    }
    return *src;
}

void SetAssetSource(std::unique_ptr<AssetSource> source) {
    std::lock_guard<std::mutex> lock(globalMutex());
    globalSource() = std::move(source);
    desktopRootStorage().clear();  // not a desktop source any more; GetAssetSource() re-roots one
}

std::unique_ptr<AssetSource> MakeDesktopAssetSource(const std::string& root) {
    return std::make_unique<DesktopAssetSource>(fs::path(root));
}

void SetPortableAssetRoot(const std::string& projectRoot) {
    std::lock_guard<std::mutex> lock(portableRootMutex());
    portableRootStorage() = projectRoot.empty() ? fs::path() : fs::path(projectRoot);
}

std::string ResolveAssetPath(const std::string& path) {
    if (path.empty()) return path;
    std::error_code ec;
    if (fs::exists(fs::path(path), ec) && !ec) return path;

    // A relative path means "under the asset source's root", which Exists()/ReadAll() honour but
    // callers that open the returned path themselves (miniaudio) resolve against the working
    // directory. When something has moved that (a native file dialog), anchor it at the root.
    const fs::path relative(path);
    if (relative.is_relative()) {
        const fs::path root = DesktopRoot();
        if (!root.empty()) {
            const fs::path anchored = root / relative;
            if (fs::exists(anchored, ec) && !ec) return anchored.string();
        }
    }

    const fs::path rescued = RescueForeignProjectPath(path);
    return rescued.empty() ? path : rescued.string();
}

std::string ToPortableAssetPath(const std::string& path) {
    if (path.empty()) return path;
    const fs::path projectRoot = PortableAssetRoot();
    if (projectRoot.empty()) return path;

    std::string normalized = path;
    std::replace(normalized.begin(), normalized.end(), '\\', '/');

    const fs::path candidate(normalized);
    const bool posixRooted = normalized.front() == '/';
    if (!candidate.is_absolute() && !posixRooted) {
        return normalized;
    }

    std::error_code ec;
    const fs::path relative = fs::relative(candidate, projectRoot, ec);
    if (!ec && !relative.empty()) {
        const std::string generic = relative.generic_string();
        if (generic.rfind("..", 0) != 0 && generic != ".") return generic;
    }

    for (std::string_view folder : kProjectFolders) {
        for (size_t at = normalized.find(folder); at != std::string::npos;
             at = normalized.find(folder, at + 1)) {
            const std::string tail = normalized.substr(at + 1);
            std::error_code existsEc;
            if (fs::exists(projectRoot / fs::path(tail), existsEc) && !existsEc) return tail;
        }
    }
    return path;
}

}
