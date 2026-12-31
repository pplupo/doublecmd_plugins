#include "diagram_render.h"

#include "diagram_render_local.h"
#include "vegalite_spec.h"

#include "../../3rdparty/nlohmann_json/json.hpp"

#include <cairo.h>
#include <librsvg/rsvg.h>

#include <unistd.h>
#include <spawn.h>
#include <sys/wait.h>
#include <poll.h>
#include <signal.h>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <cstdio>
#include <cstdarg>
#include <cmath>
#include <cctype>
#include <algorithm>

extern char **environ;

namespace {

// std::stod() throws std::invalid_argument/std::out_of_range on
// non-numeric or overflowing input, and every call site here feeds it
// text captured by a regex group that's only constrained to "not a
// quote character" (e.g. foreignObjRe's width="([^"]+)"), not to
// actually being numeric -- real mermaid/plantuml SVG output that
// doesn't match the common case (a plain number, optionally with a "px"
// unit stod itself already tolerates by stopping at the first
// non-numeric character) would throw here, uncaught, crashing the
// process. Never confirmed as the exact cause of the "markdownview
// crashes on add/use" reports, but a real, unguarded exception risk on
// this exact code path regardless.
double safeStod(const std::string &s, double fallback = 0.0) {
    try {
        return std::stod(s);
    } catch (const std::exception &) {
        return fallback;
    }
}

struct ProcessResult { bool started = false; int exitCode = -1; std::string stdoutData; };

// Same posix_spawn+poll subprocess runner used elsewhere in this project
// (e.g. diagramview's DiagramRenderer) -- no Qt event loop needed.
ProcessResult runProcess(const std::string &exe, const std::vector<std::string> &args, int timeoutMs)
{
    ProcessResult result;
    int outPipe[2];
    if (pipe(outPipe) != 0) return result;

    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_adddup2(&actions, outPipe[1], STDOUT_FILENO);
    posix_spawn_file_actions_addclose(&actions, outPipe[0]);
    posix_spawn_file_actions_addclose(&actions, outPipe[1]);

    std::vector<char *> argv;
    argv.push_back(const_cast<char *>(exe.c_str()));
    for (auto &a : args) argv.push_back(const_cast<char *>(a.c_str()));
    argv.push_back(nullptr);

    pid_t pid = -1;
    int rc = posix_spawnp(&pid, exe.c_str(), &actions, nullptr, argv.data(), environ);
    posix_spawn_file_actions_destroy(&actions);
    close(outPipe[1]);
    if (rc != 0) { close(outPipe[0]); return result; }
    result.started = true;

    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    bool timedOut = false;
    char buf[8192];
    while (true) {
        auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
                              deadline - std::chrono::steady_clock::now()).count();
        if (remaining <= 0) { timedOut = true; break; }
        struct pollfd pfd { outPipe[0], POLLIN, 0 };
        int pr = poll(&pfd, 1, (int)remaining);
        if (pr < 0) break;
        if (pr == 0) { timedOut = true; break; }
        if (pfd.revents & (POLLIN | POLLHUP)) {
            ssize_t n = read(outPipe[0], buf, sizeof(buf));
            if (n > 0) result.stdoutData.append(buf, (size_t)n);
            else break;
        } else break;
    }
    close(outPipe[0]);
    if (timedOut) kill(pid, SIGKILL);
    int status = 0;
    waitpid(pid, &status, 0);
    if (!timedOut && WIFEXITED(status)) result.exitCode = WEXITSTATUS(status);
    return result;
}

std::string httpGet(const std::string &url, int timeoutMs = 15000) {
    ProcessResult r = runProcess("curl", {"-s", "-L", "--max-time", std::to_string(timeoutMs / 1000), url}, timeoutMs + 2000);
    if (r.exitCode != 0) return {};
    return r.stdoutData;
}

std::string base64UrlEncode(const std::string &data) {
    static const char *tbl = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    std::string out;
    size_t i = 0;
    for (; i + 2 < data.size(); i += 3) {
        unsigned v = ((unsigned char)data[i] << 16) | ((unsigned char)data[i + 1] << 8) | (unsigned char)data[i + 2];
        out += tbl[(v >> 18) & 0x3F]; out += tbl[(v >> 12) & 0x3F];
        out += tbl[(v >> 6) & 0x3F]; out += tbl[v & 0x3F];
    }
    if (i + 1 == data.size()) {
        unsigned v = (unsigned char)data[i] << 16;
        out += tbl[(v >> 18) & 0x3F]; out += tbl[(v >> 12) & 0x3F];
    } else if (i + 2 == data.size()) {
        unsigned v = ((unsigned char)data[i] << 16) | ((unsigned char)data[i + 1] << 8);
        out += tbl[(v >> 18) & 0x3F]; out += tbl[(v >> 12) & 0x3F]; out += tbl[(v >> 6) & 0x3F];
    }
    return out; // no padding, matches Qt's OmitTrailingEquals
}

std::string toHex(const std::string &data) {
    static const char *hex = "0123456789abcdef";
    std::string out;
    for (unsigned char c : data) { out += hex[c >> 4]; out += hex[c & 0xF]; }
    return out;
}

// Service bases, each overridable from the ini (see
// MarkdownEngine::setDiagramServiceUrl). Mermaid and PlantUML keep their
// own dedicated services; Kroki is used for Vega-Lite alone, which has no
// comparable single-purpose service.
//
// Routing all three through Kroki was tried and reverted. Measured
// 2026-09-08, be precise about which half of that holds: Kroki's mermaid
// backend was returning HTTP 500 after ~30s for every request, including
// `graph TD\nA-->B`, while mermaid.ink answered the same diagram in ~2.4s
// -- so for Mermaid it was not slower, it was unusable. For PlantUML the
// two were comparable (Kroki ~0.18s warm vs plantuml.com ~0.22s), so that
// half is a consistency choice, not a latency one. Each of these accepts a
// self-hosted instance at the same URL shape, so the configurability that
// motivated Kroki survives the revert.
std::string g_mermaidBaseUrl = "https://mermaid.ink";
std::string g_plantUmlBaseUrl = "http://www.plantuml.com/plantuml";
std::string g_krokiBaseUrl = "https://kroki.io";

// Trailing slashes are trimmed so each caller below can splice a path on
// without doubling the separator.
std::string trimTrailingSlashes(const std::string &url) {
    std::string trimmed = url;
    while (!trimmed.empty() && trimmed.back() == '/') trimmed.pop_back();
    return trimmed;
}

// POSTs one diagram to the configured Kroki endpoint and returns the SVG
// it renders back, or empty on any failure. Only ```vegalite uses this;
// Mermaid and PlantUML go to their own faster services above.
//
// POST rather than Kroki's GET-with-deflated-path form: the GET URL grows
// with the diagram, and a real figure spec (data rows and all) runs well
// past what is safe to put in a URL -- which is also the part of a request
// intermediaries log. Verified live against https://kroki.io (2026-09-08).
// 15s matches what the old httpGet() allowed, deliberately: these renders
// run synchronously on the UI thread (see the comment in
// MarkdownViewerWidget::reloadContent), so the timeout is also how long a
// document full of diagrams can freeze Double Commander for. Worth knowing
// that a struggling endpoint spends the whole budget -- kroki.io's mermaid
// backend was observed 500ing at ~30s, which this abandons at 15.
std::string krokiRenderSvg(const std::string &diagramType, const std::string &source, int timeoutMs = 15000)
{
    if (g_krokiBaseUrl.empty() || source.empty()) return {};
    std::string payload = nlohmann::json{
        {"diagram_source", source},
        {"diagram_type", diagramType},
        {"output_format", "svg"},
    }.dump();

    // The body goes through a 0600 temp file rather than curl's argv.
    // Every process on the machine can read another's argv via /proc, and
    // the body here is the diagram's full source text -- precisely the
    // content this whole feature is opt-in about.
    char bodyPath[] = "/tmp/markdownview_kroki_XXXXXX";
    int fd = mkstemp(bodyPath);
    if (fd < 0) return {};
    bool written = write(fd, payload.data(), payload.size()) == (ssize_t)payload.size();
    close(fd);
    if (!written) { ::unlink(bodyPath); return {}; }

    // -f makes a non-2xx reply exit non-zero rather than handing back
    // Kroki's error page as if it were an SVG -- that is what makes the
    // "fall back to the block's plain text" contract actually hold for a
    // diagram the endpoint rejects.
    // --post30x keeps a redirect a POST. Without them curl silently turns a
    // followed 301/302/303 into a GET, which Kroki answers with its landing
    // page -- the failure a self-hosted `http://kroki.internal` that
    // redirects to https would otherwise hit, and an unobvious one, since
    // the request "succeeds".
    ProcessResult r = runProcess("curl", {"-s", "-f", "-L",
                                          "--post301", "--post302", "--post303",
                                          "--max-time", std::to_string(timeoutMs / 1000),
                                          "-H", "Content-Type: application/json",
                                          "--data-binary", std::string("@") + bodyPath,
                                          g_krokiBaseUrl},
                                 timeoutMs + 2000);
    ::unlink(bodyPath);
    if (r.exitCode != 0) return {};
    return r.stdoutData;
}

cairo_status_t writeToString(void *closure, const unsigned char *data, unsigned int length) {
    auto *out = static_cast<std::string *>(closure);
    out->append(reinterpret_cast<const char *>(data), length);
    return CAIRO_STATUS_SUCCESS;
}

} // namespace

namespace DiagramRender {

// Single accent color used everywhere a diagram needs a line/border/arrow
// color, matching PlantUML's own accent below and the blockquote left-bar
// color in the theme CSS -- previously mermaid used its own generic
// "dark"/"default" built-in theme with no accent override at all, so its
// lines never matched PlantUML's explicit blue skinparam accents in the
// same document.
constexpr const char *kAccentColor = "#58a6ff";

void setMermaidBaseUrl(const std::string &url)
{
    std::string trimmed = trimTrailingSlashes(url);
    if (!trimmed.empty()) g_mermaidBaseUrl = trimmed;
}

void setPlantUmlBaseUrl(const std::string &url)
{
    std::string trimmed = trimTrailingSlashes(url);
    if (!trimmed.empty()) g_plantUmlBaseUrl = trimmed;
}

void setKrokiBaseUrl(const std::string &url)
{
    std::string trimmed = trimTrailingSlashes(url);
    if (!trimmed.empty()) g_krokiBaseUrl = trimmed;
}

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

// The theme block rides along INSIDE the source as a `%%{init}%%`
// directive rather than being a request parameter, which is why the same
// decorated string works unchanged against mermaid.ink and against a
// locally linked mermaid-little -- both hand it to the same mermaid
// dialect. Split out of renderMermaidWeb so the local path gets identical
// styling instead of quietly rendering unthemed.
//
// Top-level `"htmlLabels": false` is required in addition to the per-diagram
// sub-objects (`flowchart`, `sequence`, ...): Mermaid v11 (`data-look="neo"`
// on mermaid.ink) checks root `config.htmlLabels` when deciding between
// `<foreignObject>` HTML and native SVG `<text>`/`<tspan>` rows.
std::string mermaidWithTheme(const std::string &code, bool darkMode)
{
    std::string theme = darkMode ? "\"dark\"" : "\"default\"";
    std::string config = "%%{init: {\"theme\": " + theme +
        ", \"htmlLabels\": false"
        ", \"flowchart\": {\"htmlLabels\": false}, \"sequence\": {\"htmlLabels\": false}, "
        "\"gantt\": {\"htmlLabels\": false}, \"journey\": {\"htmlLabels\": false}, "
        "\"class\": {\"htmlLabels\": false}, \"state\": {\"htmlLabels\": false}, "
        "\"er\": {\"htmlLabels\": false}, \"pie\": {\"htmlLabels\": false}, "
        "\"c4\": {\"htmlLabels\": false}, \"themeVariables\": {\"background\": \"transparent\", "
        "\"lineColor\": \"" + std::string(kAccentColor) + "\", "
        "\"primaryBorderColor\": \"" + std::string(kAccentColor) + "\", "
        "\"secondaryBorderColor\": \"" + std::string(kAccentColor) + "\", "
        "\"tertiaryBorderColor\": \"" + std::string(kAccentColor) + "\", "
        "\"nodeBorder\": \"" + std::string(kAccentColor) + "\", "
        "\"clusterBorder\": \"" + std::string(kAccentColor) + "\", "
        "\"defaultLinkColor\": \"" + std::string(kAccentColor) + "\", "
        "\"actorBorder\": \"" + std::string(kAccentColor) + "\", "
        "\"activationBorderColor\": \"" + std::string(kAccentColor) + "\", "
        "\"labelBoxBorderColor\": \"" + std::string(kAccentColor) + "\", "
        "\"signalColor\": \"" + std::string(kAccentColor) + "\"}}}%%\n";
    return insertMermaidInitAfterFrontmatter(code, config);
}

// Same idea as mermaidWithTheme: the skinparams live in the source, so one
// decorated string serves both the web and the local renderer.
std::string plantUmlWithTheme(const std::string &code, bool darkMode)
{
    std::string modified = code;
    size_t startIdx = modified.find("@startuml");
    std::string skin = darkMode
        ? "\nskinparam backgroundColor transparent\n"
          "skinparam defaultFontColor #f0f6fc\n"
          "skinparam ParticipantBackgroundColor #21262d\n"
          "skinparam ParticipantBorderColor " + std::string(kAccentColor) + "\n"
          "skinparam ParticipantFontColor #f0f6fc\n"
          "skinparam ActorBackgroundColor #21262d\n"
          "skinparam ActorBorderColor " + std::string(kAccentColor) + "\n"
          "skinparam ActorFontColor #f0f6fc\n"
          "skinparam SequenceGroupBackgroundColor #161b22\n"
          "skinparam SequenceGroupBorderColor #8b949e\n"
          "skinparam SequenceGroupHeaderFontColor #f0f6fc\n"
          "skinparam SequenceLifeLineBorderColor " + std::string(kAccentColor) + "\n"
          "skinparam SequenceLifeLineBackgroundColor #161b22\n"
          "skinparam ArrowColor " + std::string(kAccentColor) + "\n"
          "skinparam ActivityBackgroundColor #21262d\n"
          "skinparam ActivityBorderColor " + std::string(kAccentColor) + "\n"
          "skinparam ActivityFontColor #f0f6fc\n"
          "skinparam ClassBackgroundColor #21262d\n"
          "skinparam ClassHeaderBackgroundColor #161b22\n"
          "skinparam ClassBorderColor " + std::string(kAccentColor) + "\n"
          "skinparam ClassFontColor #f0f6fc\n"
          "skinparam NoteBackgroundColor #21262d\n"
          "skinparam NoteBorderColor " + std::string(kAccentColor) + "\n"
          "skinparam NoteFontColor #f0f6fc\n"
        : "\nskinparam backgroundColor transparent\n"
          "skinparam ParticipantBorderColor " + std::string(kAccentColor) + "\n"
          "skinparam ActorBorderColor " + std::string(kAccentColor) + "\n"
          "skinparam SequenceLifeLineBorderColor " + std::string(kAccentColor) + "\n"
          "skinparam ArrowColor " + std::string(kAccentColor) + "\n"
          "skinparam ActivityBorderColor " + std::string(kAccentColor) + "\n"
          "skinparam ClassBorderColor " + std::string(kAccentColor) + "\n"
          "skinparam NoteBorderColor " + std::string(kAccentColor) + "\n";

    if (startIdx != std::string::npos) modified.insert(startIdx + 9, skin);
    else modified = skin + modified;
    return modified;
}

std::string renderMermaidWeb(const std::string &code, bool darkMode)
{
    return httpGet(g_mermaidBaseUrl + "/svg/" + base64UrlEncode(mermaidWithTheme(code, darkMode)));
}

std::string renderPlantUmlWeb(const std::string &code, bool darkMode)
{
    return httpGet(g_plantUmlBaseUrl + "/svg/~h" + toHex(plantUmlWithTheme(code, darkMode)));
}

std::string renderMermaid(const std::string &code, bool darkMode)
{
    if (LocalDiagram::isCompiledIn())
        return LocalDiagram::renderMermaid(mermaidWithTheme(code, darkMode));
    return renderMermaidWeb(code, darkMode);
}

std::string renderPlantUml(const std::string &code, bool darkMode)
{
    if (LocalDiagram::isCompiledIn())
        return LocalDiagram::renderPlantUml(plantUmlWithTheme(code, darkMode));
    return renderPlantUmlWeb(code, darkMode);
}

std::string renderVegaLiteWeb(const std::string &vegaLiteJson, bool darkMode)
{
    // "sans-serif" rather than the document's own CSS body family: the
    // endpoint lays the text out with ITS fonts, and asking for a family it
    // does not have buys nothing. It is also what makes the returned SVG
    // rasterize predictably here, since librsvg resolves generic
    // sans-serif locally. The spec's own config.font, if it sets one, still
    // wins -- normalizeSpec only fills defaults in underneath.
    //
    // Note the layout is still approximate across the two editions: Kroki
    // measures text with its fonts and librsvg draws it with local ones, so
    // where the two disagree a long label can shift or collide.
    std::string spec = VegaLiteSpec::normalizeSpec(vegaLiteJson, darkMode, "sans-serif");
    if (spec.empty()) return {};
    return krokiRenderSvg("vegalite", spec);
}

// ── Hand-written replacements for what used to be static const std::regex
// objects in this function (foreignObjRe, textTspanRe, yRe, dyRe, textYRe,
// emRe) plus fixPlantUmlSvgDark's three std::regex_replace calls. Confirmed
// via a live gdb session against the real deployed plugin: constructing ANY
// of these std::regex objects crashes with SIGSEGV, on DC's own main thread,
// with a full symbolized backtrace showing regex_traits<char>::transform ->
// collate<char>::transform dispatching into
// codecvt<char16_t,char,__mbstate_t>::do_unshift -- a char-collate call
// landing in a completely unrelated char16_t codecvt facet. That is libstdc++
// locale facet-ID corruption/mismatch, not a stack or threading problem (both
// were tried first, in this exact order, and neither changed the crash).
// Every pattern in this file is simple enough to hand-write; doing so removes
// the dependency on libstdc++'s <regex>/<locale> machinery here entirely,
// rather than continuing to chase an unreliable library facility. ──

// Regex `\bNAME\s*=\s*"[^"]*"` generalized to any attribute name: finds the
// next `name="value"` (tolerant of whitespace around `=`) starting at `from`,
// requiring a non-word character (or start of string) immediately before
// `name` -- the hand-rolled equivalent of \b. Returns false if not found.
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

// Regex `\bNAME\s*=\s*"(-?[0-9]*\.?[0-9]+)em"`: like findQuotedAttr, but the
// quoted value must be exactly a number immediately followed by "em".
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
// "dy=" (proper \b handling already keeps these from colliding -- "dy=" is
// never mistaken for a standalone "y=" since 'd' immediately precedes it).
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

// Regex `\s+` collapse-to-single-space, mirroring QString::simplified()'s
// intent (used on tspanAttrs after stripping y/dy).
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

// Removes one findNumericEmAttr-style match from a string, if present.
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

        size_t fEnd = s.find("</foreignObject>", tagEnd + 1);
        if (fEnd == std::string::npos) return false;

        std::string body = s.substr(tagEnd + 1, fEnd - (tagEnd + 1));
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
        matchEnd = fEnd + 16;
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

    // Tokenize into words keeping per-character bold/italic style.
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

// Converts `<foreignObject width="W" height="H">...HTML...</foreignObject>`
// into multi-line, word-wrapped SVG `<text>` rows so both librsvg and
// QSvgRenderer draw multi-line HTML labels (from mermaid-little or explicit
// `htmlLabels: true` diagrams) cleanly inside their boxes.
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
        std::string name = tag.substr(nameStart, p - nameStart);
        for (char &c : name) c = (char)tolower((unsigned char)c);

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
        snprintf(buf, sizeof(buf),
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

// True when `<text` at `svg[textPos]` sits inside a centered Mermaid `.label`
// group (e.g. `<g class="label" style="" transform="translate(0, -61.3)">`),
// where Mermaid v11 relies on `#mermaid-svg .node .label text { text-anchor:
// middle; }` rather than an attribute on `<text>`.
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

// Processes escaped inline HTML style tags (`<b>`, `</b>`, `<strong>`,
// `</strong>`, `<i>`, `</i>`, `<em>`, `</em>`) inside a decoded inner-tspan
// string (Mermaid's `htmlLabels: false` mode emits literal `&lt;b&gt;` etc.
// and splits a space around them) and appends styled runs to `rowRuns`.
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
        std::string tagName = isClose ? candidate.substr(1) : candidate;
        for (char &c : tagName) c = (char)tolower((unsigned char)c);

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

// Unpacks Mermaid v10/v11 `<text><tspan class="text-outer-tspan row" ...>`
// blocks into one standalone `<text xml:space="preserve" x="..." y="...">`
// element per row, and ensures `xml:space="preserve"` on every other `<text>`
// element so neither librsvg nor QSvgRenderer collapses spaces between
// adjacent `<tspan>` words (`<tspan>Model</tspan><tspan> fund</tspan>`).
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

        std::string baseAttrs = removeQuotedAttrByName(removeQuotedAttrByName(textAttrs, "y"), "x");
        baseAttrs = collapseWhitespace(baseAttrs);
        if (!baseAttrs.empty() && baseAttrs.back() == ' ') baseAttrs.pop_back();
        if (!baseAttrs.empty() && baseAttrs.front() != ' ') baseAttrs = " " + baseAttrs;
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

            // Find matching `</tspan>` for this outer `<tspan>`, counting nested inner `<tspan>`s.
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
                snprintf(coords, sizeof(coords), " x=\"%s\" y=\"%.2f\"", rowX.c_str(), currentY);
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

std::string fixMermaidSvgText(const std::string &svgIn, bool darkMode)
{
    std::string svg = svgIn;

    // 1. <foreignObject> HTML-label workaround -> multi-line wrapped <text> rows.
    std::string textColor = darkMode ? "#c9d1d9" : "#333333";
    {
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

    // 3. Combine single-level <tspan y="..em" dy="..em"> into an absolute pixel y on <text>.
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
                char yAttr[64];
                snprintf(yAttr, sizeof(yAttr), "y=\"%.2f\"", baselinePx);

                size_t textYMs, textYMe; std::string dummy;
                if (findQuotedAttr(textAttrs, "y", 0, textYMs, textYMe, dummy))
                    textAttrs = textAttrs.substr(0, textYMs) + yAttr + textAttrs.substr(textYMe);
                else
                    textAttrs = std::string(" ") + yAttr + textAttrs;

                tspanAttrs = removeNumericEmAttr(tspanAttrs, "y");
                tspanAttrs = removeNumericEmAttr(tspanAttrs, "dy");
                tspanAttrs = collapseWhitespace(tspanAttrs);
                if (!tspanAttrs.empty() && tspanAttrs[0] != ' ') tspanAttrs = " " + tspanAttrs;

                out.append(svg, lastEnd, ms - lastEnd);
                out += "<text" + textAttrs + "><tspan" + tspanAttrs + ">";
                lastEnd = me;
            }
            searchFrom = me;
        }
        out.append(svg, lastEnd, std::string::npos);
        svg = out;
    }

    // Remaining bare em -> px conversions.
    {
        std::string out;
        size_t lastEnd = 0, searchFrom = 0;
        size_t ms, me; std::string attrName; double emVal;
        while (findYOrDyEmAttr(svg, searchFrom, ms, me, attrName, emVal)) {
            out.append(svg, lastEnd, ms - lastEnd);
            double px = emVal * 16.0;
            char buf[64];
            snprintf(buf, sizeof(buf), "%s=\"%.2f\"", attrName.c_str(), px);
            out += buf;
            lastEnd = me;
            searchFrom = me;
        }
        out.append(svg, lastEnd, std::string::npos);
        svg = out;
    }

    return svg;
}

// Replaces every occurrence of any of `needles` with `replacement`.
std::string replaceAllOf(const std::string &s, const std::vector<std::string> &needles,
                          const std::string &replacement)
{
    std::string out;
    size_t i = 0;
    while (i < s.size()) {
        bool matched = false;
        for (const auto &needle : needles) {
            if (s.compare(i, needle.size(), needle) == 0) {
                out += replacement;
                i += needle.size();
                matched = true;
                break;
            }
        }
        if (!matched) out += s[i++];
    }
    return out;
}

std::string fixPlantUmlSvgDark(const std::string &svgIn)
{
    std::string svg = svgIn;
    // Regex `stroke="(#181818|#000000|#333333|#000|black)"`.
    svg = replaceAllOf(svg, {"stroke=\"#181818\"", "stroke=\"#000000\"", "stroke=\"#333333\"",
                             "stroke=\"#000\"", "stroke=\"black\""}, "stroke=\"#58a6ff\"");
    // Regex `stroke\s*:\s*(#181818|#000000|#333333|#000|black)` -- real
    // PlantUML/mermaid output never puts whitespace around this colon, so a
    // plain substring match covers it without reproducing \s* generically.
    svg = replaceAllOf(svg, {"stroke:#181818", "stroke:#000000", "stroke:#333333",
                             "stroke:#000", "stroke:black"}, "stroke:#58a6ff");
    // Regex `stroke-width:0\.[0-9]+` -> "stroke-width:1.0".
    {
        std::string out;
        size_t i = 0;
        static const std::string prefix = "stroke-width:0.";
        while (i < svg.size()) {
            if (svg.compare(i, prefix.size(), prefix) == 0) {
                size_t j = i + prefix.size();
                size_t digitsEnd = j;
                while (digitsEnd < svg.size() && isdigit((unsigned char)svg[digitsEnd])) ++digitsEnd;
                if (digitsEnd > j) { // at least one digit, matching [0-9]+
                    out += "stroke-width:1.0";
                    i = digitsEnd;
                    continue;
                }
            }
            out += svg[i++];
        }
        svg = out;
    }
    return svg;
}

std::vector<uint8_t> svgToHighDpiPng(const std::string &svgData, float scale, bool darkMode,
                                      int &logicalWidth, int &logicalHeight)
{
    GError *error = nullptr;
    RsvgHandle *handle = rsvg_handle_new_from_data(
        reinterpret_cast<const guint8 *>(svgData.data()), (gsize)svgData.size(), &error);
    if (!handle) { if (error) g_error_free(error); return {}; }

    gdouble w = 0, h = 0;
    gboolean hasSize = rsvg_handle_get_intrinsic_size_in_pixels(handle, &w, &h);
    if (!hasSize || w <= 0 || h <= 0) {
        RsvgRectangle vb{};
        gboolean hasViewbox = FALSE, dW = FALSE, dH = FALSE;
        rsvg_handle_get_intrinsic_dimensions(handle, &dW, nullptr, &dH, nullptr, &hasViewbox, &vb);
        if (hasViewbox && vb.width > 0 && vb.height > 0) { w = vb.width; h = vb.height; }
        else { w = 800; h = 600; }
    }
    // librsvg's reported size is trusted verbatim below with no bound at
    // all -- a percentage-based viewBox or other malformed SVG can make w/h
    // non-finite or absurdly large. cairo_image_surface_create() with a
    // pathological size can itself abort/crash (Cairo's own docs note
    // behavior is undefined beyond its internal size limits), and even a
    // "successful" multi-gigabyte allocation attempt is a crash risk on its
    // own. Same bug class as diagramview_gtk3's fitToView() zoom, which
    // needed the same kind of clamp for the same underlying reason
    // (librsvg/Cairo dimensions from renderer output, trusted unchecked).
    if (!std::isfinite(w) || !std::isfinite(h) || w <= 0 || h <= 0) {
        w = 800; h = 600;
    }
    constexpr double kMaxDim = 8000.0; // generous; well beyond any real diagram, far below a crash-risk allocation
    if (w > kMaxDim || h > kMaxDim) {
        double capScale = kMaxDim / std::max(w, h);
        w *= capScale; h *= capScale;
    }
    logicalWidth = (int)w;
    logicalHeight = (int)h;

    int pixelWidth = std::max(1, (int)(w * scale));
    int pixelHeight = std::max(1, (int)(h * scale));

    cairo_surface_t *surface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, pixelWidth, pixelHeight);
    cairo_t *cr = cairo_create(surface);

    cairo_set_source_rgba(cr, darkMode ? 0x0d / 255.0 : 0xFA / 255.0,
                              darkMode ? 0x11 / 255.0 : 0xFA / 255.0,
                              darkMode ? 0x17 / 255.0 : 0xFA / 255.0, 0.0);
    cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
    cairo_paint(cr);
    cairo_set_operator(cr, CAIRO_OPERATOR_OVER);
    cairo_scale(cr, (double)pixelWidth / w, (double)pixelHeight / h);

    RsvgRectangle viewport{0, 0, w, h};
    rsvg_handle_render_document(handle, cr, &viewport, &error);
    if (error) { g_error_free(error); error = nullptr; }

    std::string pngBytes;
    cairo_surface_write_to_png_stream(surface, writeToString, &pngBytes);

    cairo_destroy(cr);
    cairo_surface_destroy(surface);
    g_object_unref(handle);

    return std::vector<uint8_t>(pngBytes.begin(), pngBytes.end());
}

} // namespace DiagramRender
