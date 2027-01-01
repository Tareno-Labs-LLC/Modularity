#include "EngineVersion.h"

#include <cstdio>

static int failures = 0;

static void check(bool ok, const std::string& what) {
    if (ok) return;
    std::printf("FAIL  %s\n", what.c_str());
    ++failures;
}

static int compare(const std::string& a, const std::string& b) {
    return compareEngineVersions(parseEngineVersion(a), parseEngineVersion(b));
}

int main() {
    // Oldest to newest. Every pair is checked both ways.
    const std::vector<std::string> order = {
        "V6.7", "V6.8.1-R1", "V6.9-R9",
        "V7.0-NX1", "V7.0-NX2", "V7.0-A1", "V7.0-B1", "V7.0-B2", "V7.0-B10",
        "V7.0-RC1", "V7.0-RC2", "V7.0", "V7.0-R1", "V7.0-R2", "V7.0-R10",
        "V7.0.1-NX1", "V7.1-NX1", "V7.1-R1", "V7.10-A1",
    };
    for (size_t i = 0; i < order.size(); ++i) {
        for (size_t j = 0; j < order.size(); ++j) {
            const int expected = i < j ? -1 : (i > j ? 1 : 0);
            check(compare(order[i], order[j]) == expected, order[i] + " vs " + order[j]);
        }
    }

    // The same version, however it was written.
    check(compare("v7.0-r1", "V7.0-R1") == 0, "case does not matter");
    check(compare("7.0.0-R1", "V7.0-R1") == 0, "7.0.0 equals 7.0");
    check(compare("Modularity V7.0-R1 - Windows.zip", "V7.0-R1") == 0, "archive name");
    check(compare("Modularity-7.0-Release", "V7.0") == 0, "old release tag");
    check(compare("Modularity-7.0-PreRelease-2", "V7.0-B2") == 0, "old prerelease tag is a beta");
    check(compare("V7.0 Beta", "V7.0-B1") < 0, "old About text is before B1");
    check(compare("Modularity-6.8.1-PreRelease", "Modularity-6.8-Release") > 0, "6.8.1 is after 6.8");

    // Package and project minimums.
    const std::string now = MODULARITY_ENGINE_VERSION_LABEL;
    for (const char* rule : {"", "Any", "6.4+", "6.8+", "V6.7", "ModuEngine V6.7", "7.0", "7.0+", "7.0.0+", "6.10+",
                             "V7.0-B3+", "V7.0-RC1", "V7.0-R1+"}) {
        check(engineVersionSatisfies(rule, now), now + " accepts \"" + rule + "\"");
    }
    for (const char* rule : {"7.0.1+", "7.1+", "7.10+", "99.0+", "V7.0-R2+", "V7.1-NX1"}) {
        check(!engineVersionSatisfies(rule, now), now + " refuses \"" + rule + "\"");
    }
    check(engineVersionSatisfies("7.0+", "V7.0-B1"), "a beta still accepts 7.0+ packages");
    check(!engineVersionSatisfies("V7.0-R1+", "V7.0-RC2"), "a release candidate refuses R1+");

    // This build's own label and number.
    const EngineVersion label = parseEngineVersion(now);
    check(now[0] == 'V' && label.stage != EngineReleaseStage::None && label.build > 0, now + " follows the naming scheme");
    check(compareEngineVersionNumbers(label, parseEngineVersion(MODULARITY_ENGINE_VERSION_NUMBER)) == 0,
          "label and number agree");

    if (failures == 0) std::printf("EngineVersion: all checks passed (%s)\n", now.c_str());
    return failures == 0 ? 0 : 1;
}
