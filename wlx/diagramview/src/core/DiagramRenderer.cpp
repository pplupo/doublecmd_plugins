#include "DiagramRenderer.h"

#include <dlfcn.h>
#include <unistd.h>
#include <spawn.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <poll.h>
#include <signal.h>
#include <cstring>
#include <chrono>
#include <fstream>
#include <sstream>
#include <vector>
#include <map>
#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <cctype>
#include <algorithm>

extern char **environ;

namespace {

// ── Minimal subprocess runner (replaces QProcess) ──────────────────────
// Captures stdout only; timeout is enforced via poll() on the read end,
// which covers the real failure mode we care about (a hung renderer),
// same as QProcess::waitForFinished(timeoutMs) did.

struct ProcessResult {
    bool started = false;
    int exitCode = -1;
    std::string stdoutData;
};

ProcessResult runProcess(const std::string &exe, const std::vector<std::string> &args,
                          const std::string *stdinData, int timeoutMs)
{
    ProcessResult result;

    int outPipe[2];
    if (pipe(outPipe) != 0) return result;

    int inPipe[2] = {-1, -1};
    if (stdinData && pipe(inPipe) != 0) {
        close(outPipe[0]); close(outPipe[1]);
        return result;
    }

    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_adddup2(&actions, outPipe[1], STDOUT_FILENO);
    posix_spawn_file_actions_addclose(&actions, outPipe[0]);
    posix_spawn_file_actions_addclose(&actions, outPipe[1]);
    if (stdinData) {
        posix_spawn_file_actions_adddup2(&actions, inPipe[0], STDIN_FILENO);
        posix_spawn_file_actions_addclose(&actions, inPipe[0]);
        posix_spawn_file_actions_addclose(&actions, inPipe[1]);
    }

    std::vector<char *> argv;
    argv.push_back(const_cast<char *>(exe.c_str()));
    for (auto &a : args) argv.push_back(const_cast<char *>(a.c_str()));
    argv.push_back(nullptr);

    pid_t pid = -1;
    int rc = posix_spawnp(&pid, exe.c_str(), &actions, nullptr, argv.data(), environ);
    posix_spawn_file_actions_destroy(&actions);

    close(outPipe[1]);
    if (stdinData) close(inPipe[0]);

    if (rc != 0) {
        close(outPipe[0]);
        if (stdinData) close(inPipe[1]);
        return result;
    }
    result.started = true;

    if (stdinData) {
        size_t off = 0;
        while (off < stdinData->size()) {
            ssize_t n = write(inPipe[1], stdinData->data() + off, stdinData->size() - off);
            if (n <= 0) break;
            off += static_cast<size_t>(n);
        }
        close(inPipe[1]);
    }

    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    bool timedOut = false;
    char buf[8192];
    while (true) {
        auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
                              deadline - std::chrono::steady_clock::now())
                              .count();
        if (remaining <= 0) { timedOut = true; break; }

        struct pollfd pfd { outPipe[0], POLLIN, 0 };
        int pr = poll(&pfd, 1, static_cast<int>(remaining));
        if (pr < 0) break;
        if (pr == 0) { timedOut = true; break; }

        if (pfd.revents & (POLLIN | POLLHUP)) {
            ssize_t n = read(outPipe[0], buf, sizeof(buf));
            if (n > 0)
                result.stdoutData.append(buf, static_cast<size_t>(n));
            else
                break; // EOF or error
        } else {
            break;
        }
    }
    close(outPipe[0]);

    if (timedOut)
        kill(pid, SIGKILL);

    int status = 0;
    waitpid(pid, &status, 0);
    if (!timedOut && WIFEXITED(status))
        result.exitCode = WEXITSTATUS(status);
    return result;
}

bool fileExists(const std::string &path)
{
    struct stat st;
    return stat(path.c_str(), &st) == 0;
}

std::string readFile(const std::string &path)
{
    std::ifstream f(path, std::ios::binary);
    if (!f) return {};
    std::ostringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

bool writeFile(const std::string &path, const std::string &data)
{
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    if (!f) return false;
    f.write(data.data(), static_cast<std::streamsize>(data.size()));
    return f.good();
}

std::string toLower(std::string s)
{
    for (auto &c : s) c = static_cast<char>(::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string extensionOf(const std::string &path)
{
    auto slash = path.find_last_of('/');
    auto dot = path.find_last_of('.');
    if (dot == std::string::npos || (slash != std::string::npos && dot < slash))
        return {};
    return toLower(path.substr(dot + 1));
}

std::string dirOf(const std::string &path)
{
    auto slash = path.find_last_of('/');
    return slash == std::string::npos ? std::string() : path.substr(0, slash);
}

std::string base64Encode(const std::string &data)
{
    static const char table[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((data.size() + 2) / 3) * 4);
    size_t i = 0;
    while (i + 2 < data.size()) {
        unsigned v = (static_cast<unsigned char>(data[i]) << 16)
                   | (static_cast<unsigned char>(data[i + 1]) << 8)
                   | static_cast<unsigned char>(data[i + 2]);
        out += table[(v >> 18) & 0x3F];
        out += table[(v >> 12) & 0x3F];
        out += table[(v >> 6) & 0x3F];
        out += table[v & 0x3F];
        i += 3;
    }
    size_t rem = data.size() - i;
    if (rem == 1) {
        unsigned v = static_cast<unsigned char>(data[i]) << 16;
        out += table[(v >> 18) & 0x3F];
        out += table[(v >> 12) & 0x3F];
        out += "==";
    } else if (rem == 2) {
        unsigned v = (static_cast<unsigned char>(data[i]) << 16) | (static_cast<unsigned char>(data[i + 1]) << 8);
        out += table[(v >> 18) & 0x3F];
        out += table[(v >> 12) & 0x3F];
        out += table[(v >> 6) & 0x3F];
        out += '=';
    }
    return out;
}

std::string percentEncode(const std::string &data)
{
    static const char *hex = "0123456789ABCDEF";
    std::string out;
    out.reserve(data.size());
    for (unsigned char c : data) {
        if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            out += static_cast<char>(c);
        } else {
            out += '%';
            out += hex[(c >> 4) & 0xF];
            out += hex[c & 0xF];
        }
    }
    return out;
}

std::string hexEncode(const std::string &data)
{
    static const char *hex = "0123456789abcdef";
    std::string out;
    out.reserve(data.size() * 2);
    for (unsigned char c : data) {
        out += hex[(c >> 4) & 0xF];
        out += hex[c & 0xF];
    }
    return out;
}

std::string trim(const std::string &s)
{
    size_t b = s.find_first_not_of(" \t\r\n");
    if (b == std::string::npos) return {};
    size_t e = s.find_last_not_of(" \t\r\n");
    return s.substr(b, e - b + 1);
}

// std::stod throws std::out_of_range for a value beyond double's range and
// std::invalid_argument if given something it can't parse. This is reached
// from ListLoad -- an extern "C" boundary called directly by DC's Pascal
// runtime -- and a C++ exception unwinding across that boundary is undefined
// behavior, not a clean plugin-only failure.
double safeStod(const std::string &s, double fallback = 0.0)
{
    try {
        return std::stod(s);
    } catch (const std::exception &) {
        return fallback;
    }
}

} // namespace

namespace DiagramRenderer {

std::string pluginDir()
{
    Dl_info info;
    if (dladdr(reinterpret_cast<void *>(&pluginDir), &info) != 0 && info.dli_fname) {
        std::string path(info.dli_fname);
        auto slash = path.find_last_of('/');
        if (slash != std::string::npos)
            return path.substr(0, slash);
    }
    return {};
}

// ── Settings: minimal "[section]\nkey=value" INI, replacing QSettings ──

void Settings::loadOrInitDefaults(const std::string &iniPath, const std::string &pluginName)
{
    std::ifstream f(iniPath);
    std::map<std::string, std::string> values;
    if (f) {
        std::string line, section;
        while (std::getline(f, line)) {
            line = trim(line);
            if (line.empty() || line[0] == ';' || line[0] == '#') continue;
            if (line.front() == '[' && line.back() == ']') {
                section = line.substr(1, line.size() - 2);
                continue;
            }
            auto eq = line.find('=');
            if (eq == std::string::npos) continue;
            values[section + "/" + trim(line.substr(0, eq))] = trim(line.substr(eq + 1));
        }
    }

    auto getBool = [&](const std::string &key, bool def) {
        auto it = values.find(pluginName + "/" + key);
        if (it == values.end()) return def;
        return it->second == "true" || it->second == "1";
    };
    auto getStr = [&](const std::string &key, const std::string &def) {
        auto it = values.find(pluginName + "/" + key);
        return it == values.end() ? def : it->second;
    };
    auto getInt = [&](const std::string &key, int def) {
        auto it = values.find(pluginName + "/" + key);
        if (it == values.end()) return def;
        try { return std::stoi(it->second); } catch (...) { return def; }
    };

    autoReloadEnabled = getBool("auto_reload", autoReloadEnabled);
    darkMode = getBool("dark_mode", darkMode);
    useSystemDarkMode = getBool("use_system_dark_mode", useSystemDarkMode);
    renderer = getStr("renderer", renderer);
    mermaidRenderer = getStr("mermaid_renderer", mermaidRenderer);
    plantumlPath = getStr("plantuml_path", plantumlPath);
    javaPath = getStr("java_path", javaPath);
    plantumlServerUrl = getStr("plantuml_server_url", plantumlServerUrl);
    mmdcPath = getStr("mmdc_path", mmdcPath);
    mermaidServerUrl = getStr("mermaid_server_url", mermaidServerUrl);
    timeoutMs = getInt("timeout_ms", timeoutMs);

    save(iniPath, pluginName);
}

void Settings::save(const std::string &iniPath, const std::string &pluginName) const
{
    std::ofstream f(iniPath, std::ios::trunc);
    if (!f) return;
    f << "[" << pluginName << "]\n";
    f << "auto_reload=" << (autoReloadEnabled ? "true" : "false") << "\n";
    f << "dark_mode=" << (darkMode ? "true" : "false") << "\n";
    f << "use_system_dark_mode=" << (useSystemDarkMode ? "true" : "false") << "\n";
    f << "renderer=" << renderer << "\n";
    f << "mermaid_renderer=" << mermaidRenderer << "\n";
    f << "plantuml_path=" << plantumlPath << "\n";
    f << "java_path=" << javaPath << "\n";
    f << "plantuml_server_url=" << plantumlServerUrl << "\n";
    f << "mmdc_path=" << mmdcPath << "\n";
    f << "mermaid_server_url=" << mermaidServerUrl << "\n";
    f << "timeout_ms=" << timeoutMs << "\n";
}

// ── Mermaid ──────────────────────────────────────────────────────────

namespace {

// Inserts `initLine` (ending in '\n') at the top of `code`, except when `code`
// starts with a YAML frontmatter block (`---\n...\n---\n`), which Mermaid
// requires to remain on line 1 -- in that case `initLine` is placed
// immediately after the closing fence line.
std::string insertMermaidInitAfterFrontmatter(const std::string &code, const std::string &initLine)
{
    size_t i = 0;
    if (code.size() >= 3 &&
        (unsigned char)code[0] == 0xEF &&
        (unsigned char)code[1] == 0xBB &&
        (unsigned char)code[2] == 0xBF) {
        i = 3;
    }
    while (i < code.size() && (code[i] == ' ' || code[i] == '\t' || code[i] == '\r' || code[i] == '\n')) ++i;

    auto matchFenceLine = [&](size_t lineStart, bool allowDots, size_t &afterLine) -> bool {
        if (lineStart + 3 > code.size()) return false;
        bool ok = (code.compare(lineStart, 3, "---") == 0) ||
                  (allowDots && code.compare(lineStart, 3, "...") == 0);
        if (!ok) return false;
        size_t p = lineStart + 3;
        while (p < code.size() && (code[p] == ' ' || code[p] == '\t')) ++p;
        if (p < code.size() && code[p] == '\r') ++p;
        if (p == code.size()) { afterLine = p; return true; }
        if (code[p] == '\n') { afterLine = p + 1; return true; }
        return false;
    };

    size_t afterOpen = 0;
    if (matchFenceLine(i, false, afterOpen) && afterOpen < code.size()) {
        size_t linePos = afterOpen;
        while (linePos < code.size()) {
            size_t afterClose = 0;
            if (matchFenceLine(linePos, true, afterClose)) {
                std::string out = code.substr(0, afterClose);
                if (!out.empty() && out.back() != '\n') out += '\n';
                out += initLine;
                out += code.substr(afterClose);
                return out;
            }
            size_t nl = code.find('\n', linePos);
            if (nl == std::string::npos) break;
            linePos = nl + 1;
        }
    }
    return initLine + code;
}

std::string runMermaidWeb(const Settings &s, const std::string &inputPath, bool darkMode)
{
    std::string code = readFile(inputPath);
    if (code.empty()) return {};

    // Request native SVG `<text>`/`<tspan>` labels instead of HTML
    // `<foreignObject>` (neither QSvgRenderer nor librsvg renders HTML),
    // matching runMermaidLocal/runMermaidNpx's config JSON below.
    std::string theme = darkMode ? "\"dark\"" : "\"default\"";
    std::string initConfig =
        "%%{init: {\"theme\": " + theme +
        ", \"htmlLabels\": false"
        ", \"flowchart\": {\"htmlLabels\": false}, \"sequence\": {\"htmlLabels\": false}"
        ", \"gantt\": {\"htmlLabels\": false}, \"journey\": {\"htmlLabels\": false}"
        ", \"class\": {\"htmlLabels\": false}, \"state\": {\"htmlLabels\": false}"
        ", \"er\": {\"htmlLabels\": false}, \"pie\": {\"htmlLabels\": false}"
        ", \"c4\": {\"htmlLabels\": false}}}%%\n";
    std::string decorated = insertMermaidInitAfterFrontmatter(code, initConfig);

    // mermaid.ink defaults to its light "default" theme regardless of our
    // own dark background -- confirmed via a direct request that arrows and
    // edge labels render with dark strokes (#333333/#552222) unless a
    // `?theme=dark` query param is added, which switches them to light
    // strokes (#ccc/#ddd) that stay legible on our dark canvas.
    std::string url = s.mermaidServerUrl + "/svg/" + percentEncode(base64Encode(decorated)) +
                       (darkMode ? "?theme=dark" : "");

    ProcessResult r = runProcess("curl",
        {"-s", "-f", "--max-time", std::to_string(s.timeoutMs / 1000), url},
        nullptr, s.timeoutMs);
    if (r.started && r.exitCode == 0 && !r.stdoutData.empty())
        return r.stdoutData;
    return {};
}

std::string runMermaidLocal(const Settings &s, const std::string &inputPath, bool darkMode)
{
    std::string tempConfigPath = "/tmp/diagramview_mermaid_" + std::to_string(getpid()) + ".json";
    writeFile(tempConfigPath, R"({
  "htmlLabels": false,
  "flowchart": { "htmlLabels": false },
  "sequence": { "htmlLabels": false },
  "gantt": { "htmlLabels": false },
  "journey": { "htmlLabels": false },
  "class": { "htmlLabels": false },
  "state": { "htmlLabels": false },
  "er": { "htmlLabels": false },
  "pie": { "htmlLabels": false },
  "c4": { "htmlLabels": false }
})");

    std::string outputPath = "/tmp/diagramview_mermaid_" + std::to_string(getpid()) + ".svg";

    auto cleanup = [&]() {
        remove(tempConfigPath.c_str());
        remove(outputPath.c_str());
    };

    auto buildArgs = [&](bool withNpxPrefix) {
        std::vector<std::string> args;
        if (withNpxPrefix) { args.push_back("-y"); args.push_back("@mermaid-js/mermaid-cli"); }
        args.push_back("-i"); args.push_back(inputPath);
        args.push_back("-o"); args.push_back(outputPath);
        args.push_back("-e"); args.push_back("svg");
        if (darkMode) { args.push_back("--theme"); args.push_back("dark"); }
        if (fileExists(tempConfigPath)) { args.push_back("-c"); args.push_back(tempConfigPath); }
        return args;
    };

    auto tryExe = [&](const std::string &exe) -> std::string {
        ProcessResult r = runProcess(exe, buildArgs(false), nullptr, s.timeoutMs);
        if (r.started && r.exitCode == 0 && fileExists(outputPath)) {
            std::string svg = readFile(outputPath);
            cleanup();
            return svg;
        }
        return {};
    };

    // 1. configured mmdc_path  2. DC config dir  3. plugin dir  4. plain "mmdc"
    if (auto svg = tryExe(s.mmdcPath); !svg.empty()) return svg;

    std::string configDir = dirOf(s.mmdcPath); // best-effort; real config dir passed by caller via Settings if needed
    std::string pluginMmdc = pluginDir().empty() ? std::string() : pluginDir() + "/mmdc";
    if (!pluginMmdc.empty() && fileExists(pluginMmdc)) {
        if (auto svg = tryExe(pluginMmdc); !svg.empty()) return svg;
    }
    if (s.mmdcPath != "mmdc") {
        if (auto svg = tryExe("mmdc"); !svg.empty()) return svg;
    }

    cleanup();
    return {};
}

// npx auto-installs @mermaid-js/mermaid-cli on first use, which needs a
// working npm registry connection and can take much longer than
// timeoutMs*3 to resolve/download -- confirmed via a live test in this same
// environment where a bare `npx -y @mermaid-js/mermaid-cli --version`
// blocked for the full duration with zero output. Kept as a last resort
// (see renderMermaid) behind the much faster and more reliable web
// fallback, instead of before it.
std::string runMermaidNpx(const Settings &s, const std::string &inputPath, bool darkMode)
{
    std::string tempConfigPath = "/tmp/diagramview_mermaid_" + std::to_string(getpid()) + ".json";
    writeFile(tempConfigPath, R"({
  "htmlLabels": false,
  "flowchart": { "htmlLabels": false },
  "sequence": { "htmlLabels": false },
  "gantt": { "htmlLabels": false },
  "journey": { "htmlLabels": false },
  "class": { "htmlLabels": false },
  "state": { "htmlLabels": false },
  "er": { "htmlLabels": false },
  "pie": { "htmlLabels": false },
  "c4": { "htmlLabels": false }
})");

    std::string outputPath = "/tmp/diagramview_mermaid_" + std::to_string(getpid()) + ".svg";

    std::vector<std::string> args = {"-y", "@mermaid-js/mermaid-cli",
                                      "-i", inputPath, "-o", outputPath, "-e", "svg"};
    if (darkMode) { args.push_back("--theme"); args.push_back("dark"); }
    if (fileExists(tempConfigPath)) { args.push_back("-c"); args.push_back(tempConfigPath); }

    ProcessResult r = runProcess("npx", args, nullptr, s.timeoutMs * 3);
    std::string svg;
    if (r.started && r.exitCode == 0 && fileExists(outputPath))
        svg = readFile(outputPath);

    remove(tempConfigPath.c_str());
    remove(outputPath.c_str());
    return svg;
}

} // namespace

std::string renderMermaid(const Settings &s, const std::string &inputPath, bool darkMode)
{
    if (s.mermaidRenderer == "web") {
        if (auto svg = runMermaidWeb(s, inputPath, darkMode); !svg.empty()) return svg;
    }
    if (auto svg = runMermaidLocal(s, inputPath, darkMode); !svg.empty()) return svg;
    if (s.mermaidRenderer != "web") {
        if (auto svg = runMermaidWeb(s, inputPath, darkMode); !svg.empty()) return svg;
    }
    // Last resort: auto-install via npx. Tried after the web fallback since
    // it is far slower and depends on npm registry access, not just a
    // single SVG-rendering HTTP request (see runMermaidNpx's comment).
    return runMermaidNpx(s, inputPath, darkMode);
}

// ── PlantUML ─────────────────────────────────────────────────────────

namespace {

std::string runPlantUmlWeb(const Settings &s, const std::string &inputPath, bool darkMode)
{
    std::string code = readFile(inputPath);
    if (code.empty()) return {};

    // The public PlantUML server has no query param for theme -- dark
    // rendering is a distinct path prefix ("dsvg" vs "svg"), confirmed by
    // diffing actual server output: /svg/ returns background:#FFFFFF with
    // stroke:#181818, /dsvg/ returns background:#1B1B1B with
    // stroke:#E7E7E7. Passing darkMode=true to --dark-mode on the local CLI
    // path but never selecting this endpoint on the web fallback path meant
    // the web fallback (the only path that actually works when no local
    // java/plantuml install is present) always rendered black-on-dark-bg.
    std::string url = s.plantumlServerUrl + (darkMode ? "/dsvg/~h" : "/svg/~h") + hexEncode(code);

    ProcessResult r = runProcess("curl",
        {"-s", "-f", "--max-time", std::to_string(s.timeoutMs / 1000), url},
        nullptr, s.timeoutMs);
    if (r.started && r.exitCode == 0)
        return r.stdoutData;
    return {};
}

std::string runPlantUmlLocal(const Settings &s, const std::string &inputPath, bool darkMode)
{
    std::string code = readFile(inputPath);
    if (code.empty()) return {};

    std::vector<std::string> pumlArgs = {"-tsvg", "-pipe"};
    if (darkMode) pumlArgs.push_back("--dark-mode");

    std::vector<std::string> exeOptions;
    if (toLower(s.plantumlPath).size() >= 4 &&
        toLower(s.plantumlPath).compare(toLower(s.plantumlPath).size() - 4, 4, ".jar") != 0) {
        exeOptions.push_back(s.plantumlPath);
    }
    exeOptions.push_back("plantuml");
    exeOptions.push_back("/usr/bin/plantuml");

    for (const auto &exe : exeOptions) {
        ProcessResult r = runProcess(exe, pumlArgs, &code, s.timeoutMs);
        if (r.started && r.exitCode == 0 && !r.stdoutData.empty())
            return r.stdoutData;
    }

    std::vector<std::string> jarOptions;
    if (toLower(s.plantumlPath).size() >= 4 &&
        toLower(s.plantumlPath).compare(toLower(s.plantumlPath).size() - 4, 4, ".jar") == 0) {
        jarOptions.push_back(s.plantumlPath);
    }
    jarOptions.push_back("/usr/share/java/plantuml/plantuml.jar");
    jarOptions.push_back("/usr/share/plantuml/plantuml.jar");
    if (!pluginDir().empty()) jarOptions.push_back(pluginDir() + "/plantuml.jar");

    for (const auto &jar : jarOptions) {
        if (!fileExists(jar)) continue;
        std::vector<std::string> jarArgs = {"-jar", jar, "-tsvg", "-pipe"};
        if (darkMode) jarArgs.push_back("--dark-mode");

        ProcessResult r = runProcess(s.javaPath, jarArgs, &code, s.timeoutMs);
        if (r.started && r.exitCode == 0 && !r.stdoutData.empty())
            return r.stdoutData;

        if (s.javaPath != "java") {
            ProcessResult r2 = runProcess("java", jarArgs, &code, s.timeoutMs);
            if (r2.started && r2.exitCode == 0 && !r2.stdoutData.empty())
                return r2.stdoutData;
        }
    }
    return {};
}

} // namespace

std::string renderPlantUml(const Settings &s, const std::string &inputPath, bool darkMode)
{
    if (s.renderer == "web") {
        if (auto svg = runPlantUmlWeb(s, inputPath, darkMode); !svg.empty()) return svg;
        return runPlantUmlLocal(s, inputPath, darkMode);
    }
    if (auto svg = runPlantUmlLocal(s, inputPath, darkMode); !svg.empty()) return svg;
    return runPlantUmlWeb(s, inputPath, darkMode);
}

// ── SVG text baseline fixup ──────────────────────────────────────────

// ── Hand-written replacements for what used to be static const std::regex
// objects in this function (textTspanRe, yRe, dyRe, textYRe, emRe). Confirmed
// via a live gdb session against the real deployed plugin (markdownview's
// identical copy of this logic, in diagram_render.cpp): constructing ANY of
// these std::regex objects crashes with SIGSEGV, on DC's own main thread,
// with a full symbolized backtrace showing regex_traits<char>::transform ->
// collate<char>::transform dispatching into
// codecvt<char16_t,char,__mbstate_t>::do_unshift -- a char-collate call
// landing in a completely unrelated char16_t codecvt facet. That is libstdc++
// locale facet-ID corruption/mismatch, not a stack or threading problem (both
// were tried first, in that order, on this exact code, and neither changed
// the crash). Every pattern here is simple enough to hand-write; doing so
// removes the dependency on libstdc++'s <regex>/<locale> machinery entirely.

// Regex `\bNAME\s*=\s*"[^"]*"`: finds the next `name="value"` (tolerant of
// whitespace around `=`) starting at `from`, requiring a non-word character
// (or start of string) immediately before `name` -- \b's hand-rolled
// equivalent.
bool findQuotedAttr(const std::string &s, const std::string &name, size_t from,
                    size_t &matchStart, size_t &matchEnd, std::string &value)
{
    size_t pos = from;
    while (true) {
        pos = s.find(name, pos);
        if (pos == std::string::npos) return false;
        if (pos > 0) {
            char prev = s[pos - 1];
            if (isalnum((unsigned char)prev) || prev == '_') { ++pos; continue; }
        }
        size_t p = pos + name.size();
        while (p < s.size() && isspace((unsigned char)s[p])) ++p;
        if (p >= s.size() || s[p] != '=') { ++pos; continue; }
        ++p;
        while (p < s.size() && isspace((unsigned char)s[p])) ++p;
        if (p >= s.size() || s[p] != '"') { ++pos; continue; }
        size_t valStart = p + 1;
        size_t valEnd = s.find('"', valStart);
        if (valEnd == std::string::npos) return false;
        matchStart = pos;
        matchEnd = valEnd + 1;
        value = s.substr(valStart, valEnd - valStart);
        return true;
    }
}

// Validates `-?[0-9]*\.?[0-9]+` starting at `start` (at least one digit
// somewhere, at most one '.', optional leading '-'). Sets numEnd to just
// past the numeric text on success.
bool isValidEmNumber(const std::string &s, size_t start, size_t &numEnd)
{
    size_t i = start;
    if (i < s.size() && s[i] == '-') ++i;
    size_t digitCount = 0;
    bool sawDot = false;
    while (i < s.size()) {
        if (isdigit((unsigned char)s[i])) { ++i; ++digitCount; }
        else if (s[i] == '.' && !sawDot) { sawDot = true; ++i; }
        else break;
    }
    if (digitCount == 0) return false;
    numEnd = i;
    return true;
}

// Regex `\bNAME\s*=\s*"(-?[0-9]*\.?[0-9]+)em"`.
bool findNumericEmAttr(const std::string &s, const std::string &name, size_t from,
                       size_t &matchStart, size_t &matchEnd, double &emValue)
{
    size_t pos = from;
    while (true) {
        pos = s.find(name, pos);
        if (pos == std::string::npos) return false;
        if (pos > 0) {
            char prev = s[pos - 1];
            if (isalnum((unsigned char)prev) || prev == '_') { ++pos; continue; }
        }
        size_t p = pos + name.size();
        while (p < s.size() && isspace((unsigned char)s[p])) ++p;
        if (p >= s.size() || s[p] != '=') { ++pos; continue; }
        ++p;
        while (p < s.size() && isspace((unsigned char)s[p])) ++p;
        if (p >= s.size() || s[p] != '"') { ++pos; continue; }
        size_t valStart = p + 1;
        size_t numEnd;
        if (!isValidEmNumber(s, valStart, numEnd) || s.compare(numEnd, 2, "em") != 0
            || numEnd + 2 >= s.size() || s[numEnd + 2] != '"') { ++pos; continue; }
        matchStart = pos;
        matchEnd = numEnd + 3; // "em" + closing quote
        emValue = safeStod(s.substr(valStart, numEnd - valStart));
        return true;
    }
}

// Regex `\b(y|dy)\s*=\s*"(-?[0-9]*\.?[0-9]+)em"`: earliest of either "y=" or
// "dy=".
bool findYOrDyEmAttr(const std::string &s, size_t from, size_t &matchStart, size_t &matchEnd,
                     std::string &attrName, double &emValue)
{
    size_t yStart, yEnd; double yVal;
    size_t dyStart, dyEnd; double dyVal;
    bool hasY = findNumericEmAttr(s, "y", from, yStart, yEnd, yVal);
    bool hasDy = findNumericEmAttr(s, "dy", from, dyStart, dyEnd, dyVal);
    if (!hasY && !hasDy) return false;
    if (hasY && (!hasDy || yStart <= dyStart)) {
        matchStart = yStart; matchEnd = yEnd; attrName = "y"; emValue = yVal;
    } else {
        matchStart = dyStart; matchEnd = dyEnd; attrName = "dy"; emValue = dyVal;
    }
    return true;
}

// Regex `<text\b([^>]*)>\s*<tspan\b([^>]*)>`.
bool findTextTspanPair(const std::string &s, size_t from, size_t &matchStart, size_t &matchEnd,
                       std::string &textAttrs, std::string &tspanAttrs)
{
    size_t pos = from;
    while (true) {
        pos = s.find("<text", pos);
        if (pos == std::string::npos) return false;
        size_t afterTag = pos + 5;
        if (afterTag < s.size() && (isalnum((unsigned char)s[afterTag]) || s[afterTag] == '_')) { pos += 5; continue; }
        size_t textAttrsEnd = s.find('>', afterTag);
        if (textAttrsEnd == std::string::npos) return false;
        std::string tAttrs = s.substr(afterTag, textAttrsEnd - afterTag);
        size_t p = textAttrsEnd + 1;
        while (p < s.size() && isspace((unsigned char)s[p])) ++p;
        if (s.compare(p, 6, "<tspan") != 0) { pos += 5; continue; }
        size_t tspanAfter = p + 6;
        if (tspanAfter < s.size() && (isalnum((unsigned char)s[tspanAfter]) || s[tspanAfter] == '_')) { pos += 5; continue; }
        size_t tspanAttrsEnd = s.find('>', tspanAfter);
        if (tspanAttrsEnd == std::string::npos) return false;
        textAttrs = tAttrs;
        tspanAttrs = s.substr(tspanAfter, tspanAttrsEnd - tspanAfter);
        matchStart = pos;
        matchEnd = tspanAttrsEnd + 1;
        return true;
    }
}

// Regex `\s+` collapse-to-single-space (mirrors QString::simplified()'s
// intent, matching the original comment here).
std::string collapseWhitespace(const std::string &s)
{
    std::string out;
    out.reserve(s.size());
    bool inSpace = false;
    for (char c : s) {
        if (isspace((unsigned char)c)) {
            if (!inSpace) out += ' ';
            inSpace = true;
        } else {
            out += c;
            inSpace = false;
        }
    }
    return out;
}

std::string removeNumericEmAttr(const std::string &s, const std::string &name)
{
    size_t ms, me; double v;
    if (!findNumericEmAttr(s, name, 0, ms, me, v)) return s;
    return s.substr(0, ms) + s.substr(me);
}

// Finds `<foreignObject ...>...</foreignObject>` (tolerating any attribute
// order on `<foreignObject>`) and extracts its `width`, `height`, and inner
// label HTML from the outermost `<span...>...</span>` (or `<div...>`) inside.
bool findForeignObject(const std::string &s, size_t from, size_t &matchStart, size_t &matchEnd,
                       std::string &width, std::string &height, std::string &innerHtml)
{
    size_t pos = from;
    while (true) {
        pos = s.find("<foreignObject", pos);
        if (pos == std::string::npos) return false;
        size_t afterName = pos + 14;
        if (afterName >= s.size() || (!isspace((unsigned char)s[afterName]) && s[afterName] != '>')) {
            pos += 14;
            continue;
        }
        size_t tagEnd = s.find('>', afterName);
        if (tagEnd == std::string::npos) return false;
        std::string foAttrs = s.substr(afterName, tagEnd - afterName);

        size_t wMs, wMe, hMs, hMe;
        std::string w, h;
        if (!findQuotedAttr(foAttrs, "width", 0, wMs, wMe, w) || w.empty() ||
            !findQuotedAttr(foAttrs, "height", 0, hMs, hMe, h) || h.empty()) {
            pos = tagEnd + 1;
            continue;
        }

        size_t foClose = s.find("</foreignObject>", tagEnd + 1);
        if (foClose == std::string::npos) return false;

        std::string body = s.substr(tagEnd + 1, foClose - (tagEnd + 1));
        std::string extracted = body;
        size_t spanPos = body.find("<span");
        if (spanPos != std::string::npos) {
            size_t spanOpenEnd = body.find('>', spanPos);
            size_t spanClose = body.rfind("</span>");
            if (spanOpenEnd != std::string::npos && spanClose != std::string::npos && spanClose > spanOpenEnd) {
                extracted = body.substr(spanOpenEnd + 1, spanClose - (spanOpenEnd + 1));
            }
        }

        matchStart = pos;
        matchEnd = foClose + 16; // strlen("</foreignObject>")
        width = std::move(w);
        height = std::move(h);
        innerHtml = std::move(extracted);
        return true;
    }
}

struct StyledTextRun {
    std::string text;
    bool bold = false;
    bool italic = false;
};

void appendUtf8Codepoint(std::string &out, uint32_t cp)
{
    if (cp <= 0x7F) {
        out += (char)cp;
    } else if (cp <= 0x7FF) {
        out += (char)(0xC0 | (cp >> 6));
        out += (char)(0x80 | (cp & 0x3F));
    } else if (cp <= 0xFFFF) {
        out += (char)(0xE0 | (cp >> 12));
        out += (char)(0x80 | ((cp >> 6) & 0x3F));
        out += (char)(0x80 | (cp & 0x3F));
    } else if (cp <= 0x10FFFF) {
        out += (char)(0xF0 | (cp >> 18));
        out += (char)(0x80 | ((cp >> 12) & 0x3F));
        out += (char)(0x80 | ((cp >> 6) & 0x3F));
        out += (char)(0x80 | (cp & 0x3F));
    }
}

std::string decodeHtmlEntities(const std::string &in)
{
    std::string out;
    out.reserve(in.size());
    for (size_t i = 0; i < in.size(); ++i) {
        if (in[i] == '&') {
            size_t semi = in.find(';', i + 1);
            if (semi != std::string::npos && semi - i <= 12) {
                std::string ent = in.substr(i + 1, semi - (i + 1));
                if (ent == "amp") { out += '&'; i = semi; continue; }
                if (ent == "lt") { out += '<'; i = semi; continue; }
                if (ent == "gt") { out += '>'; i = semi; continue; }
                if (ent == "quot") { out += '"'; i = semi; continue; }
                if (ent == "apos" || ent == "#39") { out += '\''; i = semi; continue; }
                if (ent == "nbsp" || ent == "#160") { out += ' '; i = semi; continue; }
                if (ent == "ndash") { appendUtf8Codepoint(out, 0x2013); i = semi; continue; }
                if (ent == "mdash") { appendUtf8Codepoint(out, 0x2014); i = semi; continue; }
                if (ent == "hellip") { appendUtf8Codepoint(out, 0x2026); i = semi; continue; }
                if (ent == "bull") { appendUtf8Codepoint(out, 0x2022); i = semi; continue; }
                if (ent == "middot") { appendUtf8Codepoint(out, 0x00B7); i = semi; continue; }
                if (ent == "lsquo") { appendUtf8Codepoint(out, 0x2018); i = semi; continue; }
                if (ent == "rsquo") { appendUtf8Codepoint(out, 0x2019); i = semi; continue; }
                if (ent == "ldquo") { appendUtf8Codepoint(out, 0x201C); i = semi; continue; }
                if (ent == "rdquo") { appendUtf8Codepoint(out, 0x201D); i = semi; continue; }
                if (ent == "rarr") { appendUtf8Codepoint(out, 0x2192); i = semi; continue; }
                if (ent == "larr") { appendUtf8Codepoint(out, 0x2190); i = semi; continue; }
                if (ent == "harr") { appendUtf8Codepoint(out, 0x2194); i = semi; continue; }
                if (ent == "times") { appendUtf8Codepoint(out, 0x00D7); i = semi; continue; }
                if (ent == "minus") { appendUtf8Codepoint(out, 0x2212); i = semi; continue; }
                if (ent == "le") { appendUtf8Codepoint(out, 0x2264); i = semi; continue; }
                if (ent == "ge") { appendUtf8Codepoint(out, 0x2265); i = semi; continue; }
                if (ent == "ne") { appendUtf8Codepoint(out, 0x2260); i = semi; continue; }
                if (!ent.empty() && ent[0] == '#') {
                    char *endPtr = nullptr;
                    unsigned long cp = 0;
                    if (ent.size() > 2 && (ent[1] == 'x' || ent[1] == 'X'))
                        cp = std::strtoul(ent.c_str() + 2, &endPtr, 16);
                    else if (ent.size() > 1)
                        cp = std::strtoul(ent.c_str() + 1, &endPtr, 10);
                    if (endPtr && *endPtr == '\0' && cp > 0 && cp <= 0x10FFFF) {
                        appendUtf8Codepoint(out, (uint32_t)cp);
                        i = semi;
                        continue;
                    }
                }
            }
        }
        out += in[i];
    }
    return out;
}

std::string escapeXmlText(const std::string &in)
{
    std::string out;
    out.reserve(in.size() + 8);
    for (char c : in) {
        switch (c) {
            case '&': out += "&amp;"; break;
            case '<': out += "&lt;"; break;
            case '>': out += "&gt;"; break;
            case '"': out += "&quot;"; break;
            default:  out += c; break;
        }
    }
    return out;
}

size_t utf8CharCount(const std::string &s)
{
    size_t n = 0;
    for (unsigned char c : s) {
        if ((c & 0xC0) != 0x80) ++n;
    }
    return n;
}

std::vector<StyledTextRun> trimStyledLine(const std::vector<StyledTextRun> &line)
{
    std::vector<StyledTextRun> res = line;
    while (!res.empty()) {
        auto &s = res.front().text;
        size_t first = s.find_first_not_of(' ');
        if (first == std::string::npos) res.erase(res.begin());
        else { if (first > 0) s.erase(0, first); break; }
    }
    while (!res.empty()) {
        auto &s = res.back().text;
        size_t last = s.find_last_not_of(' ');
        if (last == std::string::npos) res.pop_back();
        else { if (last + 1 < s.size()) s.erase(last + 1); break; }
    }
    return res;
}

std::vector<std::vector<StyledTextRun>> wrapStyledLine(const std::vector<StyledTextRun> &runs, size_t maxChars)
{
    std::vector<StyledTextRun> trimmed = trimStyledLine(runs);
    if (trimmed.empty()) return {{}};
    if (maxChars == 0) return {trimmed};

    struct WordToken { std::vector<StyledTextRun> parts; size_t charLen = 0; };
    std::vector<WordToken> words;
    WordToken cur;
    for (const auto &r : trimmed) {
        size_t i = 0;
        while (i < r.text.size()) {
            if (r.text[i] == ' ') {
                if (cur.charLen > 0) { words.push_back(std::move(cur)); cur = WordToken{}; }
                while (i < r.text.size() && r.text[i] == ' ') ++i;
            } else {
                size_t sp = r.text.find(' ', i);
                std::string chunk = (sp == std::string::npos) ? r.text.substr(i) : r.text.substr(i, sp - i);
                cur.charLen += utf8CharCount(chunk);
                if (!cur.parts.empty() && cur.parts.back().bold == r.bold && cur.parts.back().italic == r.italic)
                    cur.parts.back().text += chunk;
                else
                    cur.parts.push_back({std::move(chunk), r.bold, r.italic});
                i = (sp == std::string::npos) ? r.text.size() : sp;
            }
        }
    }
    if (cur.charLen > 0) words.push_back(std::move(cur));
    if (words.empty()) return {{}};

    std::vector<std::vector<StyledTextRun>> lines;
    std::vector<StyledTextRun> curLine;
    size_t curLen = 0;
    for (const auto &w : words) {
        if (!curLine.empty() && curLen + 1 + w.charLen > maxChars) {
            lines.push_back(std::move(curLine));
            curLine.clear();
            curLen = 0;
        }
        if (!curLine.empty()) {
            curLine.back().text += ' ';
            curLen += 1;
        }
        for (const auto &p : w.parts) {
            if (!curLine.empty() && curLine.back().bold == p.bold && curLine.back().italic == p.italic)
                curLine.back().text += p.text;
            else
                curLine.push_back(p);
        }
        curLen += w.charLen;
    }
    if (!curLine.empty()) lines.push_back(std::move(curLine));
    return lines;
}

std::string convertForeignObjectToSvgText(double w, double h, const std::string &innerHtml,
                                          const std::string &textColor)
{
    std::vector<std::vector<StyledTextRun>> logicalLines(1);
    bool bold = false, italic = false;
    bool pendingBlockBreak = false;

    auto pushText = [&](const std::string &raw) {
        std::string decoded = collapseWhitespace(decodeHtmlEntities(raw));
        if (decoded.empty()) return;
        if (pendingBlockBreak) {
            if (decoded == " ") return;
            if (!logicalLines.back().empty()) logicalLines.emplace_back();
            pendingBlockBreak = false;
        }
        if (!logicalLines.back().empty() &&
            logicalLines.back().back().bold == bold &&
            logicalLines.back().back().italic == italic) {
            logicalLines.back().back().text += decoded;
        } else {
            logicalLines.back().push_back({std::move(decoded), bold, italic});
        }
    };

    size_t i = 0;
    while (i < innerHtml.size()) {
        size_t lt = innerHtml.find('<', i);
        if (lt == std::string::npos) {
            pushText(innerHtml.substr(i));
            break;
        }
        if (lt > i) pushText(innerHtml.substr(i, lt - i));
        size_t gt = innerHtml.find('>', lt + 1);
        if (gt == std::string::npos) {
            pushText(innerHtml.substr(lt));
            break;
        }

        std::string tag = innerHtml.substr(lt + 1, gt - (lt + 1));
        size_t p = 0;
        while (p < tag.size() && isspace((unsigned char)tag[p])) ++p;
        bool isClose = (p < tag.size() && tag[p] == '/');
        if (isClose) ++p;
        while (p < tag.size() && isspace((unsigned char)tag[p])) ++p;
        size_t nameStart = p;
        while (p < tag.size() && (isalnum((unsigned char)tag[p]) || tag[p] == '-')) ++p;
        std::string name = toLower(tag.substr(nameStart, p - nameStart));

        if (name == "br") {
            if (pendingBlockBreak && !logicalLines.back().empty()) {
                logicalLines.emplace_back();
                pendingBlockBreak = false;
            }
            logicalLines.emplace_back();
        } else if (name == "p" || name == "div") {
            if (!logicalLines.back().empty()) pendingBlockBreak = true;
        } else if (name == "b" || name == "strong") {
            bold = !isClose;
        } else if (name == "i" || name == "em") {
            italic = !isClose;
        }
        i = gt + 1;
    }

    size_t maxChars = (w > 40.0) ? std::max<size_t>(10, (size_t)(w / 8.0)) : 0;
    std::vector<std::vector<StyledTextRun>> rows;
    for (const auto &line : logicalLines) {
        auto wrapped = wrapStyledLine(line, maxChars);
        for (auto &wr : wrapped) rows.push_back(std::move(wr));
    }
    while (!rows.empty() && rows.back().empty()) rows.pop_back();
    if (rows.empty()) return {};

    size_t n = rows.size();
    double lineH = (n > 1 && h >= (double)n * 16.0) ? std::min(24.0, h / (double)n) : 18.0;
    double firstBaseline = h / 2.0 - ((double)(n - 1) * lineH) / 2.0 + 5.0;

    std::string out;
    for (size_t idx = 0; idx < n; ++idx) {
        if (rows[idx].empty()) continue;
        char buf[320];
        std::snprintf(buf, sizeof(buf),
                      "<text xml:space=\"preserve\" x=\"%.2f\" y=\"%.2f\" text-anchor=\"middle\" "
                      "font-family=\"sans-serif\" font-size=\"14px\" fill=\"%s\">",
                      w / 2.0, firstBaseline + (double)idx * lineH, textColor.c_str());
        out += buf;
        for (const auto &run : rows[idx]) {
            if (run.bold || run.italic) {
                out += "<tspan";
                if (run.bold) out += " font-weight=\"bold\"";
                if (run.italic) out += " font-style=\"italic\"";
                out += ">" + escapeXmlText(run.text) + "</tspan>";
            } else {
                out += escapeXmlText(run.text);
            }
        }
        out += "</text>";
    }
    return out;
}

std::string removeQuotedAttrByName(const std::string &s, const std::string &name)
{
    size_t ms, me; std::string v;
    if (!findQuotedAttr(s, name, 0, ms, me, v)) return s;
    return s.substr(0, ms) + s.substr(me);
}

bool parseSvgLengthToPx(const std::string &val, double emBasePx, double &outPx)
{
    size_t b = 0;
    while (b < val.size() && isspace((unsigned char)val[b])) ++b;
    size_t numEnd = 0;
    if (!isValidEmNumber(val, b, numEnd)) return false;
    double v = safeStod(val.substr(b, numEnd - b));
    size_t u = numEnd;
    while (u < val.size() && isspace((unsigned char)val[u])) ++u;
    if (val.compare(u, 2, "em") == 0) outPx = v * emBasePx;
    else outPx = v;
    return true;
}

bool attrsHaveTextAnchor(const std::string &attrs)
{
    size_t ms, me; std::string val;
    if (findQuotedAttr(attrs, "text-anchor", 0, ms, me, val) && !val.empty()) return true;
    if (findQuotedAttr(attrs, "style", 0, ms, me, val) && val.find("text-anchor") != std::string::npos) return true;
    return false;
}

bool isCenteredMermaidLabelContext(const std::string &svg, size_t textPos)
{
    size_t windowStart = (textPos > 300) ? (textPos - 300) : 0;
    std::string ctx = svg.substr(windowStart, textPos - windowStart);
    size_t lbl = ctx.rfind("class=\"label");
    if (lbl == std::string::npos) return false;
    std::string afterLbl = ctx.substr(lbl);
    if (afterLbl.find("translate(-") != std::string::npos) return false;
    return true;
}

void appendDecodedInnerSpanText(const std::string &rawXmlText, bool spanBold, bool spanItalic,
                                bool &tagBold, bool &tagItalic, bool &trimLeadingSpaceAfterOpenTag,
                                std::vector<StyledTextRun> &rowRuns)
{
    std::string decoded = decodeHtmlEntities(rawXmlText);
    size_t i = 0;
    auto emitChunk = [&](std::string chunk) {
        if (chunk.empty()) return;
        if (trimLeadingSpaceAfterOpenTag && chunk[0] == ' ') {
            chunk.erase(0, 1);
        }
        if (chunk.empty()) return;
        trimLeadingSpaceAfterOpenTag = false;
        bool b = spanBold || tagBold;
        bool it = spanItalic || tagItalic;
        if (!rowRuns.empty() && rowRuns.back().bold == b && rowRuns.back().italic == it)
            rowRuns.back().text += chunk;
        else
            rowRuns.push_back({std::move(chunk), b, it});
    };

    while (i < decoded.size()) {
        size_t lt = decoded.find('<', i);
        if (lt == std::string::npos) {
            emitChunk(decoded.substr(i));
            break;
        }
        size_t gt = decoded.find('>', lt + 1);
        if (gt == std::string::npos) {
            emitChunk(decoded.substr(i));
            break;
        }
        std::string candidate = decoded.substr(lt + 1, gt - (lt + 1));
        bool isClose = (!candidate.empty() && candidate[0] == '/');
        std::string tagName = toLower(isClose ? candidate.substr(1) : candidate);

        if (tagName == "b" || tagName == "strong" || tagName == "i" || tagName == "em") {
            std::string before = decoded.substr(i, lt - i);
            if (isClose) {
                if (!before.empty() && before.back() == ' ') before.pop_back();
                emitChunk(std::move(before));
                if (!before.empty()) {
                    // handled above
                } else if (!rowRuns.empty() && !rowRuns.back().text.empty() && rowRuns.back().text.back() == ' ') {
                    rowRuns.back().text.pop_back();
                    if (rowRuns.back().text.empty()) rowRuns.pop_back();
                }
                if (tagName == "b" || tagName == "strong") tagBold = false;
                else tagItalic = false;
            } else {
                emitChunk(std::move(before));
                if (tagName == "b" || tagName == "strong") tagBold = true;
                else tagItalic = true;
                trimLeadingSpaceAfterOpenTag = true;
            }
            i = gt + 1;
        } else {
            emitChunk(decoded.substr(i, gt + 1 - i));
            i = gt + 1;
        }
    }
}

std::string normalizeMermaidTextElements(const std::string &svg)
{
    std::string out;
    out.reserve(svg.size() + 256);
    size_t pos = 0;

    while (pos < svg.size()) {
        size_t textPos = svg.find("<text", pos);
        if (textPos == std::string::npos) {
            out.append(svg, pos, std::string::npos);
            break;
        }
        size_t afterName = textPos + 5;
        if (afterName < svg.size() &&
            (isalnum((unsigned char)svg[afterName]) || svg[afterName] == '_' || svg[afterName] == '-')) {
            out.append(svg, pos, afterName - pos);
            pos = afterName;
            continue;
        }

        out.append(svg, pos, textPos - pos);
        size_t openEnd = svg.find('>', afterName);
        if (openEnd == std::string::npos) {
            out.append(svg, textPos, std::string::npos);
            break;
        }

        bool selfClosingText = (openEnd > afterName && svg[openEnd - 1] == '/');
        if (selfClosingText) {
            out.append(svg, textPos, openEnd + 1 - textPos);
            pos = openEnd + 1;
            continue;
        }

        size_t closePos = svg.find("</text>", openEnd + 1);
        if (closePos == std::string::npos) {
            out.append(svg, textPos, std::string::npos);
            break;
        }

        std::string textAttrs = svg.substr(afterName, openEnd - afterName);
        std::string textBody = svg.substr(openEnd + 1, closePos - (openEnd + 1));

        size_t spMs, spMe; std::string spVal;
        if (!findQuotedAttr(textAttrs, "xml:space", 0, spMs, spMe, spVal)) {
            textAttrs = " xml:space=\"preserve\"" + textAttrs;
        }

        if (textBody.find("text-outer-tspan") == std::string::npos) {
            out += "<text" + textAttrs + ">" + textBody + "</text>";
            pos = closePos + 7;
            continue;
        }

        double currentY = 0.0;
        {
            size_t yMs, yMe; std::string yStr;
            if (findQuotedAttr(textAttrs, "y", 0, yMs, yMe, yStr))
                parseSvgLengthToPx(yStr, 16.0, currentY);
        }

        std::string baseAttrs = trim(collapseWhitespace(
            removeQuotedAttrByName(removeQuotedAttrByName(textAttrs, "y"), "x")));
        if (!baseAttrs.empty()) baseAttrs = " " + baseAttrs;
        if (!attrsHaveTextAnchor(baseAttrs) && isCenteredMermaidLabelContext(svg, textPos)) {
            baseAttrs += " text-anchor=\"middle\"";
        }

        bool tagBold = false, tagItalic = false;
        std::string rebuilt;
        size_t scan = 0;
        while (scan < textBody.size()) {
            size_t outerStart = textBody.find("<tspan", scan);
            if (outerStart == std::string::npos) break;
            size_t outerAttrsStart = outerStart + 6;
            if (outerAttrsStart < textBody.size() &&
                (isalnum((unsigned char)textBody[outerAttrsStart]) || textBody[outerAttrsStart] == '_')) {
                scan = outerAttrsStart;
                continue;
            }
            size_t outerOpenEnd = textBody.find('>', outerAttrsStart);
            if (outerOpenEnd == std::string::npos) break;

            bool outerSelfClose = (outerOpenEnd > outerAttrsStart && textBody[outerOpenEnd - 1] == '/');
            std::string outerAttrs = textBody.substr(
                outerAttrsStart, (outerSelfClose ? outerOpenEnd - 1 : outerOpenEnd) - outerAttrsStart);

            std::string rowX = "0";
            {
                size_t xMs, xMe; std::string xVal;
                if (findQuotedAttr(outerAttrs, "x", 0, xMs, xMe, xVal) && !xVal.empty())
                    rowX = xVal;
            }
            double yPx = 0.0, dyPx = 0.0;
            bool hasY = false;
            {
                size_t aMs, aMe; std::string aVal;
                if (findQuotedAttr(outerAttrs, "y", 0, aMs, aMe, aVal) && parseSvgLengthToPx(aVal, 16.0, yPx))
                    hasY = true;
                if (findQuotedAttr(outerAttrs, "dy", 0, aMs, aMe, aVal))
                    parseSvgLengthToPx(aVal, 16.0, dyPx);
            }
            if (hasY) currentY = yPx + dyPx;
            else currentY += dyPx;

            if (outerSelfClose) {
                scan = outerOpenEnd + 1;
                continue;
            }

            int depth = 1;
            size_t p = outerOpenEnd + 1;
            size_t outerBodyEnd = std::string::npos;
            while (p < textBody.size() && depth > 0) {
                size_t nextOpen = textBody.find("<tspan", p);
                size_t nextClose = textBody.find("</tspan>", p);
                if (nextClose == std::string::npos) break;
                if (nextOpen != std::string::npos && nextOpen < nextClose) {
                    size_t gt = textBody.find('>', nextOpen + 6);
                    if (gt == std::string::npos) break;
                    if (textBody[gt - 1] != '/') ++depth;
                    p = gt + 1;
                } else {
                    --depth;
                    if (depth == 0) outerBodyEnd = nextClose;
                    p = nextClose + 8;
                }
            }
            if (outerBodyEnd == std::string::npos) break;

            std::string rowInner = textBody.substr(outerOpenEnd + 1, outerBodyEnd - (outerOpenEnd + 1));
            std::vector<StyledTextRun> rowRuns;
            bool trimLeadingAfterTag = false;

            size_t ri = 0;
            while (ri < rowInner.size()) {
                size_t inPos = rowInner.find("<tspan", ri);
                if (inPos == std::string::npos) {
                    appendDecodedInnerSpanText(rowInner.substr(ri), false, false,
                                               tagBold, tagItalic, trimLeadingAfterTag, rowRuns);
                    break;
                }
                if (inPos > ri) {
                    appendDecodedInnerSpanText(rowInner.substr(ri, inPos - ri), false, false,
                                               tagBold, tagItalic, trimLeadingAfterTag, rowRuns);
                }
                size_t inGt = rowInner.find('>', inPos + 6);
                if (inGt == std::string::npos) break;
                if (rowInner[inGt - 1] == '/') { ri = inGt + 1; continue; }

                std::string inAttrs = rowInner.substr(inPos + 6, inGt - (inPos + 6));
                size_t inClose = rowInner.find("</tspan>", inGt + 1);
                if (inClose == std::string::npos) break;

                bool spBold = false, spItalic = false;
                size_t fMs, fMe; std::string fVal;
                if (findQuotedAttr(inAttrs, "font-weight", 0, fMs, fMe, fVal) &&
                    (fVal == "bold" || fVal == "600" || fVal == "700" || fVal == "800" || fVal == "900"))
                    spBold = true;
                if (findQuotedAttr(inAttrs, "font-style", 0, fMs, fMe, fVal) &&
                    (fVal == "italic" || fVal == "oblique"))
                    spItalic = true;
                if (findQuotedAttr(inAttrs, "style", 0, fMs, fMe, fVal)) {
                    if (fVal.find("font-weight: bold") != std::string::npos ||
                        fVal.find("font-weight:bold") != std::string::npos) spBold = true;
                    if (fVal.find("font-style: italic") != std::string::npos ||
                        fVal.find("font-style:italic") != std::string::npos) spItalic = true;
                }

                appendDecodedInnerSpanText(rowInner.substr(inGt + 1, inClose - (inGt + 1)),
                                           spBold, spItalic, tagBold, tagItalic,
                                           trimLeadingAfterTag, rowRuns);
                ri = inClose + 8;
            }

            if (!rowRuns.empty()) {
                char coords[96];
                std::snprintf(coords, sizeof(coords), " x=\"%s\" y=\"%.2f\"", rowX.c_str(), currentY);
                rebuilt += "<text" + baseAttrs + coords + ">";
                for (const auto &run : rowRuns) {
                    if (run.bold || run.italic) {
                        rebuilt += "<tspan";
                        if (run.bold) rebuilt += " font-weight=\"bold\"";
                        if (run.italic) rebuilt += " font-style=\"italic\"";
                        rebuilt += ">" + escapeXmlText(run.text) + "</tspan>";
                    } else {
                        rebuilt += escapeXmlText(run.text);
                    }
                }
                rebuilt += "</text>";
            }
            scan = p;
        }

        out += rebuilt;
        pos = closePos + 7;
    }

    return out;
}

std::string fixMermaidSvgText(const std::string &svgData, bool darkMode)
{
    std::string svg = svgData;

    // 1. <foreignObject> HTML-label workaround -> multi-line wrapped <text> rows.
    {
        std::string textColor = darkMode ? "#c9d1d9" : "#333333";
        std::string out;
        size_t lastEnd = 0, searchFrom = 0;
        size_t ms, me; std::string wStr, hStr, inner;
        while (findForeignObject(svg, searchFrom, ms, me, wStr, hStr, inner)) {
            out.append(svg, lastEnd, ms - lastEnd);
            out += convertForeignObjectToSvgText(safeStod(wStr), safeStod(hStr), inner, textColor);
            lastEnd = me;
            searchFrom = me;
        }
        out.append(svg, lastEnd, std::string::npos);
        svg = out;
    }

    // 2. Unpack Mermaid v10/v11 multi-row `text-outer-tspan` blocks into
    //    standalone `<text xml:space="preserve">` rows and preserve word spaces
    //    on all other `<text>` elements.
    svg = normalizeMermaidTextElements(svg);

    // 3. Fold single-level <text ...><tspan y="..em" dy="..em"> into an absolute
    //    pixel y="" on the parent <text>, dropping y/dy from that first tspan.
    {
        std::string out;
        size_t lastEnd = 0, searchFrom = 0;
        size_t ms, me; std::string textAttrs, tspanAttrs;
        while (findTextTspanPair(svg, searchFrom, ms, me, textAttrs, tspanAttrs)) {
            size_t yMs, yMe, dyMs, dyMe; double yEm, dyEm;
            bool hasY = findNumericEmAttr(tspanAttrs, "y", 0, yMs, yMe, yEm);
            bool hasDy = findNumericEmAttr(tspanAttrs, "dy", 0, dyMs, dyMe, dyEm);
            if (hasY && hasDy) {
                double baselinePx = (yEm + dyEm) * 16.0 - 2.0;
                char buf[64];
                std::snprintf(buf, sizeof(buf), "y=\"%.2f\"", baselinePx);

                size_t textYMs, textYMe; std::string dummy;
                if (findQuotedAttr(textAttrs, "y", 0, textYMs, textYMe, dummy)) {
                    textAttrs = textAttrs.substr(0, textYMs) + buf + textAttrs.substr(textYMe);
                } else {
                    textAttrs = std::string(" ") + buf + textAttrs;
                }

                tspanAttrs = removeNumericEmAttr(tspanAttrs, "y");
                tspanAttrs = removeNumericEmAttr(tspanAttrs, "dy");
                tspanAttrs = collapseWhitespace(tspanAttrs);
                tspanAttrs = trim(tspanAttrs);
                if (!tspanAttrs.empty()) tspanAttrs = " " + tspanAttrs;

                out.append(svg, lastEnd, ms - lastEnd);
                out += "<text" + textAttrs + "><tspan" + tspanAttrs + ">";
                lastEnd = me;
            }
            searchFrom = me;
        }
        out.append(svg, lastEnd, std::string::npos);
        svg = out;
    }

    // Convert any remaining y/dy em values (outside the pattern above) to
    // pixel values in place.
    {
        std::string out;
        size_t lastEnd = 0, searchFrom = 0;
        size_t ms, me; std::string attrName; double emVal;
        while (findYOrDyEmAttr(svg, searchFrom, ms, me, attrName, emVal)) {
            out.append(svg, lastEnd, ms - lastEnd);
            double pxValue = emVal * 16.0;
            char buf[64];
            std::snprintf(buf, sizeof(buf), "%s=\"%.2f\"", attrName.c_str(), pxValue);
            out += buf;
            lastEnd = me;
            searchFrom = me;
        }
        out.append(svg, lastEnd, std::string::npos);
        svg = out;
    }

    return svg;
}

} // namespace DiagramRenderer
