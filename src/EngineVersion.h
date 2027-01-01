#pragma once
// The engine's version, in one place. To cut a new build, change the label here:
// the About window, the launcher, package compatibility, the archive names CMake and
// build.ps1 produce all follow it.
//
// Labels are V<major>.<minor>-<stage><build>, oldest stage first:
//   V7.0-NX1  NEXT build
//   V7.0-A1   alpha
//   V7.0-B1   beta
//   V7.0-RC1  release candidate
//   V7.0-R1   release
//
// CMakeLists.txt and build.ps1 read the next line as text, so keep it a plain #define.
#define MODULARITY_ENGINE_VERSION_LABEL "V7.0-R1"

// The plain number behind the label. It names folders on disk (the global package store)
// and stamps compiled scripts, so it only changes when the numbers in the label do.
#define MODULARITY_ENGINE_VERSION_NUMBER "7.0.0"

#include <cctype>
#include <string>
#include <vector>

enum class EngineReleaseStage { None = 0, Next, Alpha, Beta, ReleaseCandidate, Release };

struct EngineVersion {
    std::vector<int> numbers;                            // {7, 0}; empty when nothing parsed
    EngineReleaseStage stage = EngineReleaseStage::None; // None for a bare "7.0" or "6.8+"
    int build = 0;                                       // 1 in R1; 0 when not given
};

// Reads the labels above and the older spellings still found in projects, packages and
// release tags: "7.0.0", "6.8+", "V6.7", "ModuEngine V6.7", "V7.0 Beta", "7.0-release",
// "Modularity-7.0-PreRelease-2". The old prereleases count as betas.
inline EngineVersion parseEngineVersion(const std::string& text) {
    auto isDigit = [](char c) { return std::isdigit(static_cast<unsigned char>(c)) != 0; };
    auto isAlpha = [](char c) { return std::isalpha(static_cast<unsigned char>(c)) != 0; };
    size_t i = 0;
    auto readNumber = [&]() {
        int value = 0;
        for (; i < text.size() && isDigit(text[i]); ++i) {
            if (value < 100000000) value = value * 10 + (text[i] - '0');
        }
        return value;
    };
    auto skipSeparators = [&]() {
        while (i < text.size() && (text[i] == '-' || text[i] == ' ' || text[i] == '_' || text[i] == '.')) ++i;
    };
    auto readWord = [&]() {
        std::string word;
        for (; i < text.size() && isAlpha(text[i]); ++i) {
            word += static_cast<char>(std::tolower(static_cast<unsigned char>(text[i])));
        }
        return word;
    };

    EngineVersion version;
    while (i < text.size() && !isDigit(text[i])) ++i;
    while (i < text.size() && isDigit(text[i])) {
        version.numbers.push_back(readNumber());
        if (i + 1 < text.size() && text[i] == '.' && isDigit(text[i + 1])) ++i;
        else break;
    }
    if (version.numbers.empty()) return version;

    skipSeparators();
    std::string word = readWord();
    if (word == "pre") { // "Pre-Release"
        skipSeparators();
        word += readWord();
    }
    if (word == "nx" || word == "next") version.stage = EngineReleaseStage::Next;
    else if (word == "a" || word == "alpha") version.stage = EngineReleaseStage::Alpha;
    else if (word == "b" || word == "beta" || word == "prerelease") version.stage = EngineReleaseStage::Beta;
    else if (word == "rc") version.stage = EngineReleaseStage::ReleaseCandidate;
    else if (word == "r" || word == "release") version.stage = EngineReleaseStage::Release;
    else return version;

    skipSeparators();
    version.build = readNumber();
    return version;
}

// -1, 0 or 1, numbers only: "7.0" and "7.0.0" are equal.
inline int compareEngineVersionNumbers(const EngineVersion& a, const EngineVersion& b) {
    const size_t count = a.numbers.size() > b.numbers.size() ? a.numbers.size() : b.numbers.size();
    for (size_t i = 0; i < count; ++i) {
        const int av = i < a.numbers.size() ? a.numbers[i] : 0;
        const int bv = i < b.numbers.size() ? b.numbers[i] : 0;
        if (av != bv) return av < bv ? -1 : 1;
    }
    return 0;
}

// -1, 0 or 1: numbers first, then NX < A < B < RC < R, then the build number. A version
// with no stage is an old-style release, so "V7.0" sorts after V7.0-RC9 and before V7.0-R1.
inline int compareEngineVersions(const EngineVersion& a, const EngineVersion& b) {
    if (const int numbers = compareEngineVersionNumbers(a, b)) return numbers;
    auto rank = [](EngineReleaseStage stage) {
        return static_cast<int>(stage == EngineReleaseStage::None ? EngineReleaseStage::Release : stage);
    };
    if (rank(a.stage) != rank(b.stage)) return rank(a.stage) < rank(b.stage) ? -1 : 1;
    if (a.build != b.build) return a.build < b.build ? -1 : 1;
    return 0;
}

// Whether `current` meets a minimum such as "6.8+" or "V7.0-RC2+". A minimum with no stage
// accepts every build of that version, betas included, as it always has. An empty or
// unreadable version on either side counts as met.
inline bool engineVersionSatisfies(const std::string& minimum, const std::string& current) {
    const EngineVersion required = parseEngineVersion(minimum);
    const EngineVersion have = parseEngineVersion(current);
    if (required.numbers.empty() || have.numbers.empty()) return true;
    return required.stage == EngineReleaseStage::None ? compareEngineVersionNumbers(have, required) >= 0
                                                      : compareEngineVersions(have, required) >= 0;
}
