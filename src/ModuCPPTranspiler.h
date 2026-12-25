#pragma once
#include "Common.h"
struct ModuCPPTranspileResult {
    std::string generatedSource;
    std::string className;
    bool generatedC = false;
    std::string cBackendNote;
    // Every filesystem lookup the output depends on (quoted #include resolution, sibling
    // headers) and whether the path existed. A cached result stays valid only while each
    // of these still answers the same.
    std::vector<std::pair<std::string, bool>> probedPaths;
    // The output also depends on the contents of an included project header, which the cache
    // key does not cover; such a result is not cached.
    bool readsProjectHeaders = false;
};
class ModuCPPTranspiler {
public:
    static bool shouldTranspile(const fs::path& sourcePath, const std::string& sourceText);
    bool transpile(const fs::path& sourcePath, const std::string& sourceText, ModuCPPTranspileResult& outResult, std::string& error) const;
    // Identifies everything besides the source and its probed paths that the output depends
    // on (this engine build, the loaded language packs, the C-backend switch). Empty when it
    // cannot be determined, which disables caching.
    static std::string cacheIdentity();
};
