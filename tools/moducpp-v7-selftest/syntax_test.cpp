// syntax_test <repo root> <work dir>: checks the diagnostics of the V7 syntax, then builds
// Features.moducpp through ScriptCompiler and writes the path of the library to <work dir>/script.txt.
#include "ModuCPPTranspiler.h"
#include "ScriptCompiler.h"

#include <fstream>
#include <iostream>

namespace {
bool gFailed = false;

void expect(bool ok, const std::string& what, const std::string& detail = "") {
    std::cout << (ok ? "ok " : "FAILED ") << what << "\n";
    if (!ok) { gFailed = true; std::cout << "    " << detail << "\n"; }
}

bool transpile(const std::string& body, std::string& output) {
    const std::string source = "add ModuCPP;\nadd ModuEngine;\npublic class Probe : ModuNode {\n" + body + "\n}\n";
    ModuCPPTranspileResult result;
    std::string error;
    const bool ok = ModuCPPTranspiler().transpile("Probe.moducpp", source, result, error);
    output = ok ? result.generatedSource : error;
    return ok;
}
void rejects(const std::string& what, const std::string& body, const std::string& message) {
    std::string output;
    const bool ok = transpile(body, output);
    expect(!ok && output.find(message) != std::string::npos, "rejects " + what, output.substr(0, 400));
}
void accepts(const std::string& what, const std::string& body, const std::string& generated) {
    std::string output;
    const bool ok = transpile(body, output);
    expect(ok && output.find(generated) != std::string::npos, "accepts " + what,
           ok ? "generated code has no '" + generated + "'" : output);
}
} // namespace

int main(int argc, char** argv) {
    if (argc < 3) return 2;
    const fs::path root = argv[1], work = argv[2];

    rejects("both collision callbacks", "void OnCollideEnter(Col a) { }\nvoid OnCollisionEnter(Col a) { }", "OnCollisionEnter");
    rejects("a SoundSet without a slot count", "public SoundSet stone;", "slot count");
    rejects("a label on a group", "[Label(\"A\")] public int a, b;", "on its own line");
    rejects("a dictionary with one type", "private Dictionary(string) names;", "key type and a value type");
    rejects("out declaring inline", "bool F(out int v) { v = 1; return true; }\nvoid Begin() { F(out int v); }", "cannot declare");
    rejects("new with arguments and a list", "void Begin() { Vec3 v = new Vec3(1, 2, 3) { 4 }; }", "not both");

    accepts("OnCollideEnter alone", "void OnCollideEnter(Col a) { }", "Script_OnCollideEnter");
    accepts("OnCollisionEnter alone", "void OnCollisionEnter(Col a) { }", "Script_OnCollideEnter");
    accepts("grouped fields", "public float a = 1, b;", "float b");
    accepts("commas inside an initializer", "public Vec3 a = Vec3(1, 2, 3), b;", " b");
    accepts("then and to left in", "private int n;\nWhen(n > 0) to n = 0;\nvoid Begin() { if (n > 0) then n = 1; }", "n = 1");
    accepts("words named like the keywords", "void Begin() { int then = 1; int to = then; int out = to; }", "int out = to");
    accepts("text that looks like syntax", "void Begin() { AddLog(\"x then y, new Vec3(1), out z\"); }", "x then y, new Vec3(1), out z");

    ScriptBuildConfig config;
    config.optimization = ScriptOptimizationLevel::None;
    config.scriptsDir = root;
    config.outDir = work / "bin";
    for (const char* dir : {"src", "include", "src/ThirdParty", "src/ThirdParty/glm", "src/ThirdParty/glad",
                            "src/ThirdParty/ModuGUI", "src/ThirdParty/ModuGUI/backends", "src/ThirdParty/glfw/include"})
        config.includeDirs.push_back(root / dir);
    config.defines = {"MODU_SCRIPTING=1"};
    config.linuxLinkLibs = {"pthread", "dl"};
    ScriptCompiler compiler;
    ScriptBuildCommands commands;
    ScriptCompileOutput output;
    std::string error;
    const bool built = compiler.makeCommands(config, root / "tools/moducpp-v7-selftest/Features.moducpp", commands, error) &&
        compiler.compile(commands, output, error);
    expect(built, "Features.moducpp compiles", error + "\n" + output.compileLog.substr(0, 4000) + output.linkLog.substr(0, 1000));
    if (built) std::ofstream(work / "script.txt") << (output.producedBinaryPath.empty() ? commands.binaryPath : output.producedBinaryPath).string();
    return gFailed ? 1 : 0;
}
