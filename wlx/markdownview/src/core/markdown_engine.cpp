#include "markdown_engine.h"
#include "diagram_render.h"
#include "latex_render.h"
#include "chart_render_vegalite.h"
#include "vegalite_spec.h"
#include "embedded_fonts.h"

#include <md4c-html.h>

#include <cstdlib>
#include <cstdio>
#include <cstdarg>
#include <cctype>
#include <fstream>
#include <sstream>
#include <vector>
#include <set>
#include <sys/stat.h>
#include <dirent.h>
#include <map>
#include <algorithm>

namespace MarkdownEngine {

namespace {

bool fileExists(const std::string &path) { struct stat st; return stat(path.c_str(), &st) == 0; }

// Maps a math font's .clm1 file path -- the identifier renderFileToHtml()/
// renderTextToHtml()'s mathFontClmPath parameter takes, and what's
// actually persisted in the ini -- to MicroTeX's own internal registered
// name (LatexFontEntry::canonicalName, read from the font file itself; see
// latex_render.h's comment on that field). A path is used as the
// identifier rather than a display name specifically so a user can point
// the ini straight at any .clm1/.otf pair of their own with zero
// name-matching involved, and so "this path doesn't resolve to anything
// loadable" collapses to exactly the same case as "no path given" (see
// resolveMathFontCanonicalName() below) -- passing an unresolved name
// straight to MicroTeX::parse() doesn't fail gracefully: confirmed live
// via a debug build + gdb backtrace that it segfaults deep inside
// env.upem() on a null font pointer instead of throwing or falling back.
// Populated for the fonts known at init() time; resolveMathFontCanonicalName()
// extends it lazily for any other path it's asked to resolve.
std::map<std::string, std::string> g_clmPathToCanonical;

// Resolves a persisted/ini clmPath selector to the canonical name
// MicroTeX::parse() needs, loading the font on demand via addLatexFont()
// if init() didn't already know about it (e.g. an ini path outside the
// fonts dir). Always returns a name safe to pass to MicroTeX::parse() --
// empty for "use the default font", covering both an empty selector and
// any selector that fails to resolve to a real, valid math font.
std::string resolveMathFontCanonicalName(const std::string &clmPathSelector) {
    if (clmPathSelector.empty()) return "";
    auto it = g_clmPathToCanonical.find(clmPathSelector);
    if (it != g_clmPathToCanonical.end()) return it->second;

    // Not seen before: try loading it now. Matching .otf is assumed to sit
    // right next to the .clm1 under the same stem -- the same convention
    // init()'s embedded/auto-discovered fonts already use.
    std::string canonical;
    static const std::string clmExt = ".clm1";
    if (clmPathSelector.size() > clmExt.size() &&
        clmPathSelector.compare(clmPathSelector.size() - clmExt.size(), clmExt.size(), clmExt) == 0) {
        std::string otfPath = clmPathSelector.substr(0, clmPathSelector.size() - clmExt.size()) + ".otf";
        if (fileExists(clmPathSelector) && fileExists(otfPath)) {
            canonical = addLatexFont(clmPathSelector, otfPath);
        }
    }
    g_clmPathToCanonical[clmPathSelector] = canonical; // cache the failure too -- avoids retrying a bad ini path on every render
    return canonical;
}

std::string readFileUtf8(const std::string &path) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return {};
    std::ostringstream ss; ss << f.rdbuf();
    return ss.str();
}

// Plain POSIX mkdir() per path component, not GLib's g_mkdir_with_parents
// -- this file is deliberately toolkit-neutral (no Qt, no GTK), shared
// identically by both plugin variants.
void mkdirParents(const std::string &dir) {
    std::string partial;
    for (size_t i = 1; i <= dir.size(); ++i) {
        if (i == dir.size() || dir[i] == '/') {
            partial = dir.substr(0, i);
            if (!partial.empty()) mkdir(partial.c_str(), 0755); // ignore EEXIST and other errors
        }
    }
}

bool writeFileUtf8(const std::string &path, const std::string &content) {
    auto slash = path.find_last_of('/');
    if (slash != std::string::npos) mkdirParents(path.substr(0, slash));
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    if (!f) return false;
    f << content;
    return static_cast<bool>(f);
}

std::string homeDir() {
    const char *h = std::getenv("HOME");
    return h ? h : "";
}

// Set via MarkdownEngine::setPluginConfigDir() (called once from
// ListSetDefaultParams with DefaultIniName's directory) and read by the CSS
// lookup chain below, so the "plugin dir" candidate is anchored to the
// location DC actually handed the plugin instead of an independently
// guessed ~/.config/doublecmd/plugins/wlx path.
std::string g_pluginConfigDir;

// Set whenever the CSS lookup chain resolves to something other than the
// caller-supplied customCssPath as-is (i.e. customCssPath was empty/stale
// and a fallback candidate -- or a freshly-written default -- was used
// instead). Read via MarkdownEngine::getLastAutoResolvedCssPath() so
// callers can persist the actual file in use back into their ini.
std::string g_lastAutoResolvedCssPath;
double g_lastBodyPaddingPx = 0.0;
std::string g_lastBodyBgColor;
std::string g_lastBodyFgColor;
uint32_t g_lastBodyBgArgb = 0;
uint32_t g_lastBodyFgArgb = 0;

// Per-diagram-kind enable flags, set via MarkdownEngine::setDiagramEnabled()
// (called once at startup from the plugin's ini-backed settings, and again
// whenever the user flips one from the context menu). Default-on, matching
// this plugin's original always-render behavior.
bool g_mermaidEnabled = true;
bool g_plantUmlEnabled = true;
bool g_latexEnabled = true;
bool g_chartsEnabled = true;

// Physical pixels per logical pixel, set via MarkdownEngine::setDisplayScale()
// from each toolkit's own idea of it. Every SVG rasterized below is rendered
// at this multiple of its logical size and then DECLARED at logical size in
// the HTML, so it lands 1:1 on device pixels.
//
// This used to be VegaLite::setDisplayScale() alone, which was a real
// function only in the vl-convert build -- the light edition compiled the
// stub, where it is a no-op, so the scale was silently discarded and web
// renders were hardcoded to 2.0x. On an ordinary 1.0-ratio display that
// makes QTextDocument shrink every image 2:1, and it does not smooth-scale
// image data, which is exactly what "the figures look aliased" was.
double g_displayScale = 1.0;

std::string htmlUnescape(const std::string &s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ) {
        if (s.compare(i, 5, "&amp;") == 0) { out += '&'; i += 5; }
        else if (s.compare(i, 4, "&lt;") == 0) { out += '<'; i += 4; }
        else if (s.compare(i, 4, "&gt;") == 0) { out += '>'; i += 4; }
        else if (s.compare(i, 6, "&quot;") == 0) { out += '"'; i += 6; }
        else if (s.compare(i, 5, "&#39;") == 0) { out += '\''; i += 5; }
        else { out += s[i]; i += 1; }
    }
    return out;
}

std::string base64Encode(const std::vector<uint8_t> &data) {
    static const char *tbl = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    size_t i = 0;
    for (; i + 2 < data.size(); i += 3) {
        unsigned v = (data[i] << 16) | (data[i + 1] << 8) | data[i + 2];
        out += tbl[(v >> 18) & 0x3F]; out += tbl[(v >> 12) & 0x3F];
        out += tbl[(v >> 6) & 0x3F]; out += tbl[v & 0x3F];
    }
    if (i + 1 == data.size()) {
        unsigned v = data[i] << 16;
        out += tbl[(v >> 18) & 0x3F]; out += tbl[(v >> 12) & 0x3F]; out += "==";
    } else if (i + 2 == data.size()) {
        unsigned v = (data[i] << 16) | (data[i + 1] << 8);
        out += tbl[(v >> 18) & 0x3F]; out += tbl[(v >> 12) & 0x3F]; out += tbl[(v >> 6) & 0x3F]; out += "=";
    }
    return out;
}

void replaceAll(std::string &s, const std::string &from, const std::string &to) {
    size_t pos = 0;
    while ((pos = s.find(from, pos)) != std::string::npos) { s.replace(pos, from.size(), to); pos += to.size(); }
}

std::string htmlEscape(const std::string &s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        switch (c) {
            case '&': out += "&amp;"; break;
            case '<': out += "&lt;"; break;
            case '>': out += "&gt;"; break;
            default: out += c;
        }
    }
    return out;
}

// --- md_html() driver ---

void mdHtmlOutputCallback(const MD_CHAR *text, MD_SIZE size, void *userdata) {
    static_cast<std::string *>(userdata)->append(text, size);
}

// md4c's MD_FLAG_LATEXMATHSPANS pairs `$...$` naively left-to-right with no
// notion of what makes a *plausible* math span, so a literal currency
// dollar (e.g. "$1.00") gets paired with the next unrelated dollar sign
// anywhere later in the text (e.g. "$4B"), swallowing everything in
// between as one bogus math span. Confirmed live: "Testing if 2 monetary
// values such as $1.00 and $4B work." rendered with "1.00 and " eaten as
// math and "$4B work." left dangling outside it.
//
// Since md4c's own pairing can't be reached from outside the library, this
// pre-processing pass runs before md_html() and backslash-escapes any `$`
// that Pandoc's tex_math_dollars rules (the closest thing to a documented,
// widely-used disambiguation heuristic for this exact ambiguity) would
// reject as a math delimiter, so md4c never sees it as a candidate in the
// first place. Per those rules, a `$` can only open math if the next
// character is non-space, and can only close math if the previous
// character is non-space AND the next character is not a digit -- that
// last clause is exactly what rules out "$4B" as a closer for "$1.00"
// (the char after it, '4', is a digit), leaving both dollar signs literal.
// Genuine math like "$x^2$" is unaffected: 'x' isn't a digit-adjacent
// closer, so its closing "$" still qualifies. `$$...$$` display-math
// delimiters are left untouched entirely (rare enough alongside literal
// currency to not need the same treatment, and doubling the heuristic
// above for a 2-char delimiter isn't worth the added risk here).
//
// Backtick code spans and fenced code blocks are skipped verbatim -- `$`
// inside a shell snippet like `$HOME` must never be touched.
std::string escapeStrayDollars(const std::string &md) {
    std::string out;
    out.reserve(md.size());

    auto isFenceLine = [&](size_t lineStart, size_t lineEnd, char &fenceChar, size_t &fenceLen) -> bool {
        size_t p = lineStart;
        int leadingSpaces = 0;
        while (p < lineEnd && md[p] == ' ' && leadingSpaces < 3) { ++p; ++leadingSpaces; }
        if (p >= lineEnd || (md[p] != '`' && md[p] != '~')) return false;
        char c = md[p];
        size_t start = p;
        while (p < lineEnd && md[p] == c) ++p;
        if (p - start < 3) return false;
        fenceChar = c;
        fenceLen = p - start;
        return true;
    };

    bool inFence = false;
    char fenceChar = '`';
    size_t fenceLen = 0;

    // Single monotonically-advancing index over the whole document -- NOT
    // a per-line outer loop wrapping a per-line inner scan. A valid math
    // span is allowed to cross a single '\n' (only a blank line ends a
    // paragraph), so the inner scan below can legitimately consume past the
    // end of the "current" line; a per-line outer loop that re-derives
    // lineEnd and resumes from lineEnd+1 afterwards would then re-walk
    // (and re-append) whatever the inner scan already consumed on the next
    // line. Checking for a fence line only at each actual line start avoids
    // that entirely.
    size_t i = 0;
    while (i < md.size()) {
        bool atLineStart = (i == 0 || md[i - 1] == '\n');
        if (atLineStart) {
            size_t lineEnd = md.find('\n', i);
            if (lineEnd == std::string::npos) lineEnd = md.size();
            char lineFenceChar; size_t lineFenceLen;
            if (isFenceLine(i, lineEnd, lineFenceChar, lineFenceLen)) {
                if (!inFence) {
                    inFence = true; fenceChar = lineFenceChar; fenceLen = lineFenceLen;
                } else if (lineFenceChar == fenceChar && lineFenceLen >= fenceLen) {
                    inFence = false;
                }
                out.append(md, i, lineEnd - i);
                if (lineEnd < md.size()) { out += '\n'; lineEnd += 1; }
                i = lineEnd;
                continue;
            }
        }

        if (inFence) {
            size_t lineEnd = md.find('\n', i);
            if (lineEnd == std::string::npos) lineEnd = md.size();
            out.append(md, i, lineEnd - i);
            if (lineEnd < md.size()) { out += '\n'; lineEnd += 1; }
            i = lineEnd;
            continue;
        }

        char c = md[i];
        if (c == '\n') { out += c; ++i; continue; }
        if (c == '\\' && i + 1 < md.size()) { out += c; out += md[i + 1]; i += 2; continue; }
        if (c == '`') {
            size_t start = i;
            while (i < md.size() && md[i] == '`') ++i;
            size_t tickLen = i - start;
            std::string ticks(tickLen, '`');
            size_t close = md.find(ticks, i);
            // Don't let a code span's closing run of backticks belong to a
            // longer run (CommonMark requires an exact-length match); scan
            // forward if this one falls short.
            while (close != std::string::npos) {
                size_t after = close + tickLen;
                if (after >= md.size() || md[after] != '`') break;
                close = md.find(ticks, after + 1);
            }
            if (close != std::string::npos) {
                out.append(md, start, close + tickLen - start);
                i = close + tickLen;
            } else {
                out.append(md, start, i - start);
            }
            continue;
        }
        if (c == '$') {
            if (i + 1 < md.size() && md[i + 1] == '$') { out += "$$"; i += 2; continue; }
            if (i + 1 >= md.size() || isspace((unsigned char)md[i + 1])) {
                out += "\\$"; ++i; continue;
            }
            // Candidate opener; look for a valid closer up to the next
            // blank line (math can't span a paragraph break).
            size_t paraEnd = md.find("\n\n", i);
            if (paraEnd == std::string::npos) paraEnd = md.size();
            size_t k = i + 1;
            bool found = false;
            while (k < paraEnd) {
                if (md[k] == '\\') { k += 2; continue; }
                if (md[k] == '$' && !(k + 1 < md.size() && md[k + 1] == '$')) {
                    bool prevNonSpace = !isspace((unsigned char)md[k - 1]);
                    bool nextNonDigit = !(k + 1 < md.size() && isdigit((unsigned char)md[k + 1]));
                    if (prevNonSpace && nextNonDigit) { found = true; break; }
                }
                ++k;
            }
            if (found) {
                out.append(md, i, k + 1 - i);
                i = k + 1;
            } else {
                out += "\\$";
                ++i;
            }
            continue;
        }
        out += c;
        ++i;
    }
    return out;
}

std::string parseMarkdownToHtml(const std::string &markdown) {
    std::string html;
    unsigned parserFlags = MD_DIALECT_GITHUB | MD_FLAG_LATEXMATHSPANS;
    std::string preprocessed = escapeStrayDollars(markdown);
    md_html(preprocessed.data(), (MD_SIZE)preprocessed.size(), mdHtmlOutputCallback, &html, parserFlags, 0);
    return html;
}

// --- Fenced code block post-processing: vegalite/mermaid/plantuml -> image ---

// Full definition (resolveChartFonts()) is much further down, alongside
// the CSS-handling code area it used to depend on -- forward-declared here
// since it's needed by the figure renderer below, which textually
// comes first.
struct ChartCssFonts {
    std::string bodyFamily;
    std::string titleFamily;
    bool titleBold = true;
};
ChartCssFonts resolveChartFonts();

std::string renderVegaLiteImgTag(const std::string &code, bool darkMode) {
    if (!g_chartsEnabled) return {}; // caller's empty-result contract leaves the block as plain text
    int w = 0, h = 0;
    std::vector<uint8_t> png;
    // Keyed on isCompiledIn(), NOT isAvailable(): a build that ships
    // vl-convert renders figures locally or not at all. Falling back to the
    // network because self-seeding happened to fail would send specs off
    // the machine from the edition whose whole point is that it doesn't.
    if (VegaLite::isCompiledIn()) {
        ChartCssFonts fonts = resolveChartFonts();
        png = VegaLite::renderVegaLiteSpecPng(code, darkMode, fonts.bodyFamily, w, h);
    } else {
        std::string svg = DiagramRender::renderVegaLiteWeb(code, darkMode);
        // g_displayScale, not a fixed 2.0: librsvg rasterizes the vector
        // at whatever size is asked for, antialiased, so asking for
        // exactly the device pixels the image will occupy leaves the
        // toolkit no rescaling to do. Rendering at 2x and declaring 1x
        // hands QTextDocument a 2:1 downscale it performs without
        // smoothing -- fine to look at as a raw PNG, aliased on screen.
        if (!svg.empty())
            png = DiagramRender::svgToHighDpiPng(svg, (float)g_displayScale, darkMode, w, h);
    }
    if (png.empty()) return {}; // caller's empty-result contract leaves the block as plain text
    std::string b64 = base64Encode(png);
    // Same line-height:1 wrapper as every other block image here -- see
    // renderVegaLiteImgTag for why QTextDocument needs it.
    // Figure and caption go in a fixed-width table rather than as two
    // sibling paragraphs. A caption paragraph is laid out at the
    // document's full text width, so under a figure narrower than the
    // viewport it runs far wider than the image it belongs to and reads
    // as unrelated body text rather than as that figure's caption.
    // Constraining the table to the image's own width makes the caption
    // wrap to the figure's edges, which is what visually attaches them.
    // A table is used because QTextDocument's CSS support does not
    // include the max-width/margin:auto idiom this would otherwise use.
    std::string widthAttr = w > 0 ? " width=\"" + std::to_string(w) + "\"" : "";
    std::string tag = "<table class=\"figure\" align=\"center\" border=\"0\" cellspacing=\"0\" cellpadding=\"0\"" + widthAttr +
                      "><tr><td style=\"line-height:1;\">"
                      "<img src=\"data:image/png;base64," + b64 + "\"";
    if (w > 0 && h > 0) tag += " width=\"" + std::to_string(w) + "\" height=\"" + std::to_string(h) + "\"";
    tag += " /></td></tr>\n";
    // The caption, shown under the figure. reportgen.py already promotes
    // the same text to a visible caption paragraph in the PDF (see its
    // image_caption_replacer), so without this the preview is the one
    // place a figure's own key/caveats are missing -- which reads as a
    // chart that never explained its markers, when in fact the
    // explanation existed and simply had nowhere to go on screen.
    std::string caption = VegaLiteSpec::captionOf(code);
    if (!caption.empty())
        tag += "<tr><td class=\"figure-caption\"><small><em>" +
               htmlEscape(caption) + "</em></small></td></tr>\n";
    tag += "</table>\n";
    return tag;
}

// Forward-declared so fenced ```latex / ```math blocks handled inside
// replaceDiagramBlocks() below can share the exact MicroTeX + font-resolution
// pipeline as $...$ / $$...$$ spans.
std::string renderFencedMathTag(const std::string &rawCode, uint32_t fgColorArgb, const std::string &mathFontClmPath);

std::string renderDiagramImgTag(const std::string &lang, const std::string &code, bool darkMode,
                                const std::string &customCssPath, uint32_t fgColorArgb,
                                const std::string &mathFontClmPath) {
    if (lang == "vegalite") return renderVegaLiteImgTag(code, darkMode);
    if (lang == "latex" || lang == "math") return renderFencedMathTag(code, fgColorArgb, mathFontClmPath);
    std::string svg;
    if (lang == "mermaid") {
        if (!g_mermaidEnabled) return {}; // caller's empty-result contract leaves the fenced block as plain text
        svg = DiagramRender::renderMermaid(code, darkMode);
        if (!svg.empty()) svg = DiagramRender::fixMermaidSvgText(svg, darkMode);
    } else { // plantuml / puml
        if (!g_plantUmlEnabled) return {};
        svg = DiagramRender::renderPlantUml(code, darkMode);
        if (!svg.empty() && darkMode) svg = DiagramRender::fixPlantUmlSvgDark(svg);
    }
    if (svg.empty()) return {};

    // Same display-scale reasoning as renderVegaLiteImgTag above: match the
    // device pixels the image will actually occupy, rather than rasterizing
    // at a fixed 2x and letting the toolkit rescale it unsmoothed.
    int w = 0, h = 0;
    std::vector<uint8_t> png = DiagramRender::svgToHighDpiPng(svg, (float)g_displayScale, darkMode, w, h);
    if (png.empty()) return {};

    std::string b64 = base64Encode(png);
    // style="line-height:1": QTextDocument (this plugin's rich-text
    // engine) applies the SURROUNDING body text's line-height (1.6, see
    // markdownview.css) to this paragraph's reserved height too, even
    // though its only content is a single block image -- for a real
    // report chart at ~500-800px tall, 0.6x of that becomes 300-500px of
    // pure blank space between the image and whatever follows, with
    // nothing in the HTML markup itself (no stray blank paragraphs) to
    // explain it. Confirmed live via a Qt offscreen render of this exact
    // plugin's real output: this one property removes the gap entirely,
    // with the image's own displayed size completely unaffected (the
    // explicit width/height attributes below are unrelated to this).
    std::string tag = "<p align=\"center\" style=\"line-height:1;\">\n<img src=\"data:image/png;base64," + b64 + "\"";
    if (w > 0 && h > 0) tag += " width=\"" + std::to_string(w) + "\" height=\"" + std::to_string(h) + "\"";
    tag += " />\n</p>\n";
    return tag;
}

// Hand-written scanner replacing what used to be a `static const std::regex
// codeBlockRe(R"RX(<pre><code class="language-(mermaid|plantuml|puml)">
// ([\s\S]*?)</code></pre>\n?)RX")`. Confirmed via a live gdb session against
// the actual deployed plugin (full symbols, real crash): constructing this
// std::regex crashed with SIGSEGV inside std::codecvt::do_unshift, called
// from deep within libstdc++'s regex compiler's locale setup -- reproducible
// even after isolating the call onto its own thread with a 64MB stack (so
// this was NOT simply "not enough stack" as first suspected; libstdc++'s
// std::regex touches C++ locale facets on first construction, and a facet
// race/uninitialized-state issue on a freshly spawned thread in a process
// that also does its own C setlocale() -- DC does, per its own startup log
// -- is a known class of libstdc++ instability). The pattern itself is
// simple enough that a fixed-string scan removes the dependency on
// std::regex here entirely, rather than continuing to tune around an
// unreliable library facility.
struct CodeBlockMatch { size_t start, end; std::string lang, code; };

bool findNextCodeBlock(const std::string &html, size_t from, CodeBlockMatch &out) {
    static const std::string openPrefix = "<pre><code class=\"language-";
    while (true) {
        size_t openPos = html.find(openPrefix, from);
        if (openPos == std::string::npos) return false;
        size_t langStart = openPos + openPrefix.size();
        size_t langEnd = html.find('"', langStart);
        if (langEnd == std::string::npos) return false;
        std::string lang = html.substr(langStart, langEnd - langStart);
        // Must be immediately followed by `>` (matches the original
        // regex's literal `">` right after the captured language group).
        if (langEnd + 1 >= html.size() || html[langEnd + 1] != '>') { from = langEnd + 1; continue; }
        if (lang != "mermaid" && lang != "plantuml" && lang != "puml" &&
            lang != "vegalite" && lang != "latex" && lang != "math") { from = langEnd + 1; continue; }

        size_t codeStart = langEnd + 2;
        static const std::string closeTag = "</code></pre>";
        size_t closeTagPos = html.find(closeTag, codeStart);
        if (closeTagPos == std::string::npos) return false; // unterminated block, same as the regex simply not matching

        size_t blockEnd = closeTagPos + closeTag.size();
        if (blockEnd < html.size() && html[blockEnd] == '\n') ++blockEnd; // optional trailing \n, matching `\n?`

        out.start = openPos;
        out.end = blockEnd;
        out.lang = std::move(lang);
        out.code = html.substr(codeStart, closeTagPos - codeStart);
        return true;
    }
}

std::string replaceDiagramBlocks(const std::string &htmlIn, bool darkMode, const std::string &customCssPath,
                                 uint32_t fgColorArgb, const std::string &mathFontClmPath) {
    std::string out;
    size_t lastEnd = 0;
    size_t searchFrom = 0;
    CodeBlockMatch m;
    while (findNextCodeBlock(htmlIn, searchFrom, m)) {
        std::string code = htmlUnescape(m.code);
        std::string rendered = renderDiagramImgTag(m.lang, code, darkMode, customCssPath, fgColorArgb, mathFontClmPath);
        out.append(htmlIn, lastEnd, m.start - lastEnd);
        out += rendered.empty() ? htmlIn.substr(m.start, m.end - m.start) : rendered; // fall back to the plain code block on failure
        lastEnd = m.end;
        searchFrom = m.end;
    }
    out.append(htmlIn, lastEnd, std::string::npos);
    return out;
}

// --- <x-equation> post-processing: LaTeX math -> rendered image ---
// md4c-html renders MD_FLAG_LATEXMATHSPANS spans as <x-equation>...</x-equation>
// (inline) / <x-equation type="display">...</x-equation> (display) -- a
// non-standard tag by design (HTML has no native math element), meant to be
// post-processed by the consumer. That's us.

std::string renderMathTag(const std::string &tex, bool isDisplay, uint32_t fgColorArgb, const std::string &mathFontClmPath) {
    int w = 0, h = 0;
    std::vector<uint8_t> png;
    if (g_latexEnabled) {
        std::string resolvedFontName = resolveMathFontCanonicalName(mathFontClmPath);
        png = renderLatexToPng(tex, isDisplay, fgColorArgb, resolvedFontName, w, h);
    }
    if (png.empty()) {
        // Fallback: plain text, same shape as the original md4qt-based code's
        // non-LaTeX/parse-failure fallback. `tex` is the raw (unescaped)
        // source at this point, so it needs re-escaping for safe embedding.
        std::string escaped = htmlEscape(tex);
        return isDisplay ? ("<pre class=\"math block\"><code>" + escaped + "</code></pre>\n")
                          : ("<span class=\"math inline\">$" + escaped + "$</span>");
    }
    std::string b64 = base64Encode(png);
    std::string imgTag = "<img src=\"data:image/png;base64," + b64 + "\"";
    // Without explicit width/height, Qt6's QTextImageFormat has nothing
    // to read a "natural size" from at all (confirmed live: it reads back
    // 0x0), so MarkdownViewerWidget::scaleImages() skips it entirely --
    // LaTeX formulas rendered without these attributes never scaled with
    // the rest of the document's zoom. w/h here are already the PNG's own
    // logical (post-oversampling) pixel size, same as renderDiagramImgTag
    // above, so this doesn't change how large the formula renders, only
    // makes that size explicit for the zoom feature to read.
    if (w > 0 && h > 0) imgTag += " width=\"" + std::to_string(w) + "\" height=\"" + std::to_string(h) + "\"";
    imgTag += " />";
    // style="line-height:1": same fix, same reason as renderVegaLiteImgTag/
    // renderDiagramImgTag above -- QTextDocument reserves body line-height
    // (1.6x) worth of extra blank space below a block image otherwise. A
    // tall multi-line display equation is exactly the LaTeX case this
    // bites hardest.
    return isDisplay ? ("<p align=\"center\" style=\"line-height:1;\">" + imgTag + "</p>") : ("<span class=\"math inline\">" + imgTag + "</span>");
}

// Renders a fenced ```latex or ```math code block as a centered display
// equation via MicroTeX. Returns empty (preserving the original `<pre><code>`
// block via replaceDiagramBlocks()'s fallback contract) whenever LaTeX math
// rendering is toggled off, the block looks like a full LaTeX document
// (`\documentclass`, `\begin{document}`, `\usepackage`) rather than a math
// expression, or MicroTeX rejects the expression.
std::string renderFencedMathTag(const std::string &rawCode, uint32_t fgColorArgb, const std::string &mathFontClmPath) {
    if (!g_latexEnabled) return {};

    size_t b = rawCode.find_first_not_of(" \t\r\n");
    if (b == std::string::npos) return {};
    size_t e = rawCode.find_last_not_of(" \t\r\n");
    std::string tex = rawCode.substr(b, e - b + 1);

    if (tex.find("\\documentclass") != std::string::npos ||
        tex.find("\\begin{document}") != std::string::npos ||
        tex.find("\\usepackage") != std::string::npos) {
        return {};
    }

    // Strip redundant outer `$$...$$` or `\[...\]` delimiters if the author
    // included them inside the fenced math block.
    if (tex.size() >= 4 && tex.compare(0, 2, "$$") == 0 && tex.compare(tex.size() - 2, 2, "$$") == 0 &&
        tex.find("$$", 2) == tex.size() - 2) {
        tex = tex.substr(2, tex.size() - 4);
    } else if (tex.size() >= 4 && tex.compare(0, 2, "\\[") == 0 && tex.compare(tex.size() - 2, 2, "\\]") == 0) {
        tex = tex.substr(2, tex.size() - 4);
    }

    int w = 0, h = 0;
    std::string resolvedFontName = resolveMathFontCanonicalName(mathFontClmPath);
    std::vector<uint8_t> png = renderLatexToPng(tex, true, fgColorArgb, resolvedFontName, w, h);
    if (png.empty()) return {};

    std::string b64 = base64Encode(png);
    std::string imgTag = "<img src=\"data:image/png;base64," + b64 + "\"";
    if (w > 0 && h > 0) imgTag += " width=\"" + std::to_string(w) + "\" height=\"" + std::to_string(h) + "\"";
    imgTag += " />";
    return "<p align=\"center\" style=\"line-height:1;\">" + imgTag + "</p>\n";
}

// Hand-written scanner replacing what used to be
// `static const std::regex mathRe(R"(<x-equation( type="display")?>
// ([\s\S]*?)</x-equation>)")`. This is the THIRD static const std::regex in
// this plugin, and the one that was missed in the first two rounds of the
// same fix (replaceDiagramBlocks's codeBlockRe and fixMermaidSvgText's
// foreignObjRe/textTspanRe/etc, both in diagram_render.cpp) -- explaining
// why the crash persisted even after those were removed: this file has real
// LaTeX content ($$...$$), so replaceMathTags runs on every test and hit
// this regex every time regardless of what else was fixed. Confirmed root
// cause (see diagram_render.cpp's fixMermaidSvgText for the full writeup):
// std::regex construction in this process crashes inside
// std::codecvt::do_unshift via regex_traits<char>'s locale/collate setup --
// not a stack or threading issue, and not something regex-pattern-specific.
bool findXEquationTag(const std::string &s, size_t from, size_t &matchStart, size_t &matchEnd,
                      bool &isDisplay, std::string &inner)
{
    static const std::string openTag = "<x-equation";
    static const std::string closeTag = "</x-equation>";
    size_t pos = from;
    while (true) {
        pos = s.find(openTag, pos);
        if (pos == std::string::npos) return false;
        size_t p = pos + openTag.size();
        bool display = false;
        static const std::string typeDisplay = " type=\"display\"";
        if (s.compare(p, typeDisplay.size(), typeDisplay) == 0) {
            display = true;
            p += typeDisplay.size();
        }
        if (p >= s.size() || s[p] != '>') { pos += openTag.size(); continue; }
        size_t contentStart = p + 1;
        size_t closePos = s.find(closeTag, contentStart);
        if (closePos == std::string::npos) return false; // unterminated, same as no regex match
        matchStart = pos;
        matchEnd = closePos + closeTag.size();
        isDisplay = display;
        inner = s.substr(contentStart, closePos - contentStart);
        return true;
    }
}

std::string replaceMathTags(const std::string &htmlIn, uint32_t fgColorArgb, const std::string &mathFontClmPath) {
    std::string out;
    size_t lastEnd = 0, searchFrom = 0;
    size_t ms, me; bool isDisplay; std::string rawTexEscaped;
    while (findXEquationTag(htmlIn, searchFrom, ms, me, isDisplay, rawTexEscaped)) {
        std::string rawTex = htmlUnescape(rawTexEscaped);
        out.append(htmlIn, lastEnd, ms - lastEnd);
        out += renderMathTag(rawTex, isDisplay, fgColorArgb, mathFontClmPath);
        lastEnd = me;
        searchFrom = me;
    }
    out.append(htmlIn, lastEnd, std::string::npos);
    return out;
}

// --- Theming + final document wrap ---

// Single merged stylesheet covering both themes via the `body.theme-light`
// / `body.theme-dark` class selectors postProcessHtml() below always stamps
// onto <body> -- NOT `@media (prefers-color-scheme)`, which Qt's
// QTextBrowser (a QTextDocument rich-text renderer, not a browser engine)
// doesn't support at all, unlike WebKitGTK which does. A plain class
// selector is the one mechanism both toolkits actually honor identically.
// pre's white-space:pre-wrap/word-wrap:break-word below: no white-space
// rule meant the HTML default (`white-space: pre`, never wrap) applied --
// harmless on screen (QTextBrowser has its own horizontal scrollbar, so a
// too-long line just scrolls), but print has no scroll mechanism at all:
// a long code line that doesn't fit the fixed print-content width
// (printDocument() in plugin_qt6.cpp) just gets clipped at the box edge,
// silently dropping text (confirmed live against a real print, long lines
// like `<w:rPr>...Symbol...</w:rPr>` cut off exactly at the box's right
// edge -- previously masked by the table's own overshoot bug giving lines
// extra room to run into before that fix). pre-wrap keeps all the
// whitespace-preservation `pre` gives (indentation, blank lines) but
// allows wrapping at whitespace, same as an ordinary paragraph -- no more
// silent truncation either place.
const char *DEFAULT_CSS = R"(
body {
    font-family: -apple-system, BlinkMacSystemFont, "Segoe UI", Roboto, Helvetica, Arial, sans-serif;
    line-height: 1.6;
    padding: 16px;
    /* Browsers (WebKit included) omit background colors when printing by
       default to save ink, unless a page explicitly opts back in -- without
       this, printing the dark theme drops body's background-color entirely
       and the physical page prints white behind the (still dark-colored)
       text. Qt's QTextDocument print path doesn't understand this
       property at all (harmless no-op there) and needs its own fix; see
       MarkdownViewerWidget::printDocument in plugin_qt6.cpp. */
    -webkit-print-color-adjust: exact;
    print-color-adjust: exact;
}
body.theme-light { color: #24292e; background-color: #ffffff; }
body.theme-dark { color: #c9d1d9; background-color: #0d1117; }
h1, h2, h3, h4, h5, h6 {
    margin-top: 24px;
    margin-bottom: 16px;
    font-weight: 600;
    line-height: 1.25;
    color: #58a6ff;
}
h1 { font-size: 2em; padding-bottom: .3em; }
h2 { font-size: 1.5em; padding-bottom: .3em; }
h3 { font-size: 1.25em; }
h4 { font-size: 1em; }
body.theme-light h1, body.theme-light h2 { border-bottom: 1px solid #eaecef; }
body.theme-dark h1, body.theme-dark h2 { border-bottom: 1px solid #21262d; }
code {
    font-family: SFMono-Regular, Consolas, "Liberation Mono", Menlo, Courier, monospace;
    font-size: 85%;
    border-radius: 3px;
    padding: .2em .4em;
}
body.theme-light code { background-color: #e4e4e4; color: #24292e; }
body.theme-dark code { background-color: #2d333b; color: #e6edf3; }
pre {
    font-family: SFMono-Regular, Consolas, "Liberation Mono", Menlo, Courier, monospace;
    font-size: 85%;
    border-radius: 6px;
    padding: 0;
    margin: 0;
    overflow: auto;
    line-height: 1.45;
    white-space: pre-wrap;
    word-wrap: break-word;
}
body.theme-light pre { background-color: #bec0c4; color: #24292e; }
body.theme-dark pre { background-color: #2d333b; color: #e6edf3; }
pre *, code, code * {
    background-color: transparent !important;
}
table.blockquote, blockquote {
    border-left: 4px solid #58a6ff;
    padding-left: 16px;
}
table.blockquote td { padding: 8px; }
body.theme-light table.blockquote { color: #808080; }
body.theme-dark table.blockquote { color: #aaaaaa; }
table.codeblock {
    margin-top: 12px;
    margin-bottom: 12px;
}
table {
    border-collapse: collapse;
    width: 100%;
    margin-top: 0;
    margin-bottom: 16px;
}
table th, table td {
    padding: 6px 13px;
}
/* !important here isn't decorative -- the themed border rule below is
   scoped under body.theme-light/body.theme-dark for color, which raises
   its specificity above a plain "table.blockquote td" selector. Without
   this, that generic themed rule wins and re-adds borders to the
   blockquote's accent-bar table and the code block's wrapper table (note:
   avoid literal angle brackets inside CSS comments because Qt's
   QTextHtmlParser splits `<style>` on HTML-like tags even inside comments). */
table.blockquote td, table.codeblock td, table.figure td {
    border: none !important;
}
body.theme-light table th, body.theme-light table td { border: 1px solid #dfe2e5; }
body.theme-dark table th, body.theme-dark table td { border: 1px solid #30363d; }
body.theme-light table.blockquote td, body.theme-dark table.blockquote td,
body.theme-light table.codeblock td, body.theme-dark table.codeblock td,
body.theme-light table.figure td, body.theme-dark table.figure td {
    border-width: 0px;
    border-style: none;
}
table.codeblock td { padding: 12px; }
table.figure td { padding: 0; }
body.theme-light table tr:nth-child(even) { background-color: #f6f8fa; }
body.theme-dark table tr:nth-child(even) { background-color: #161b22; }
img {
    max-width: 100%;
    box-sizing: content-box;
}
hr {
    height: .25em;
    padding: 0;
    margin: 24px 0;
    background-color: #58a6ff;
    border: 0;
}
a { color: #58a6ff; text-decoration: none; }
a:hover { text-decoration: underline; }
ol.footnotes, ol.footnotes li { font-size: 0.9em; }
sup a { text-decoration: none; }
)";

struct ActiveCssSource {
    std::string css;
    bool isCustomOrOnDisk = false;
};

// CSS lookup precedence: customCssPath (the ini's theme_file_path) ->
// <dir of DefaultIniName>/markdownview.css -> ~/.config/markdownpart.css ->
// built-in DEFAULT_CSS (attempted write to <dir of DefaultIniName>/markdownview.css
// when no file exists; if writing fails, falls back cleanly to DEFAULT_CSS in memory).
ActiveCssSource resolveActiveCssSource(const std::string &customCssPath) {
    g_lastAutoResolvedCssPath.clear();

    const std::string dirCss = g_pluginConfigDir.empty() ? "" : (g_pluginConfigDir + "/markdownview.css");
    const std::string userPartCss = homeDir().empty() ? "" : (homeDir() + "/.config/markdownpart.css");

    // 1. Prioritize an existing, readable file on disk across the lookup chain.
    if (!customCssPath.empty() && fileExists(customCssPath)) {
        std::string content = readFileUtf8(customCssPath);
        if (!content.empty()) {
            return {std::move(content), true};
        }
    }
    if (!dirCss.empty() && dirCss != customCssPath && fileExists(dirCss)) {
        std::string content = readFileUtf8(dirCss);
        if (!content.empty()) {
            g_lastAutoResolvedCssPath = dirCss;
            return {std::move(content), true};
        }
    }
    if (!userPartCss.empty() && userPartCss != customCssPath && fileExists(userPartCss)) {
        std::string content = readFileUtf8(userPartCss);
        if (!content.empty()) {
            g_lastAutoResolvedCssPath = userPartCss;
            return {std::move(content), true};
        }
    }

    // 2. No readable CSS file exists: attempt to seed DEFAULT_CSS to disk; if
    //    that write fails, fall back directly to DEFAULT_CSS in memory without
    //    recording an unwritten path.
    if (!dirCss.empty() && writeFileUtf8(dirCss, DEFAULT_CSS)) {
        g_lastAutoResolvedCssPath = dirCss;
    }
    return {DEFAULT_CSS, false};
}

// --- Chart title/body font: fixed to IBM Plex Sans throughout ---
//
// charts.py (the matplotlib renderer these report documents were
// originally designed for) hardcodes PLEX_SANS = "IBM Plex Sans" for
// body/axis text and PLEX_SERIF = "IBM Plex Serif" bold for the title.
// This used to mirror that split exactly -- title in the serif, body in
// the sans -- but that meant the Vega-Lite chart renderer's title never
// actually matched markdownview.css's own body font (also IBM Plex Sans),
// which reads as "the chart ignores the document's font" even though it
// was deliberately matching a DIFFERENT source of truth (charts.py) --
// confirmed as a real complaint once seen rendered. Both fields are IBM
// Plex Sans now (title kept bold for visual weight, just not a different
// family) so the chart's title agrees with the rest of the theme it's
// embedded in. Fontconfig substitutes silently if a name isn't actually
// installed (same graceful-degradation matplotlib's font manager gets),
// so this is a best-effort match, not a guarantee of a pixel-identical
// font on every machine.
ChartCssFonts resolveChartFonts() {
    ChartCssFonts fonts;
    fonts.bodyFamily = "IBM Plex Sans";
    fonts.titleFamily = "IBM Plex Sans";
    fonts.titleBold = true;
    return fonts;
}

// Strips `/* ... */` comments (respecting quoted strings) before embedding a
// stylesheet inside `<head><style>...</style></head>`. Qt's QTextHtmlParser
// does not treat `<style>` as HTML5 rawtext -- any `<tag>` appearing inside a
// CSS comment (such as `/* ... <table> ... */` in earlier self-seeded copies
// of markdownview.css) is tokenized as an HTML element, closing `<style>`
// mid-comment and making QCss::Parser discard the entire stylesheet.
std::string stripCssComments(const std::string &css) {
    std::string out;
    out.reserve(css.size());
    char quote = 0;
    for (size_t i = 0; i < css.size(); ++i) {
        char c = css[i];
        if (quote) {
            out += c;
            if (c == '\\' && i + 1 < css.size()) {
                out += css[++i];
            } else if (c == quote) {
                quote = 0;
            }
            continue;
        }
        if (c == '"' || c == '\'') {
            quote = c;
            out += c;
            continue;
        }
        if (c == '/' && i + 1 < css.size() && css[i + 1] == '*') {
            i += 2;
            while (i + 1 < css.size() && !(css[i] == '*' && css[i + 1] == '/')) ++i;
            ++i; // step onto '/'; loop's ++i advances past it
            continue;
        }
        out += c;
    }
    return out;
}

// Trims ASCII whitespace from both ends of `s`.
std::string trimCssToken(const std::string &s) {
    size_t b = s.find_first_not_of(" \t\r\n");
    if (b == std::string::npos) return "";
    size_t e = s.find_last_not_of(" \t\r\n");
    return s.substr(b, e - b + 1);
}

// Collapses runs of ASCII whitespace into single spaces and trims ends so
// selectors like `body.theme-dark   pre` match `body.theme-dark pre`.
std::string normalizeSelectorWhitespace(const std::string &s) {
    std::string out;
    out.reserve(s.size());
    bool inSpace = true; // skip leading whitespace
    for (char c : s) {
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            if (!inSpace) { out += ' '; inSpace = true; }
        } else {
            out += c;
            inSpace = false;
        }
    }
    if (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

// Strips trailing `!important` (case-insensitive) and trims whitespace.
std::string stripCssImportant(const std::string &val) {
    std::string t = trimCssToken(val);
    if (t.size() >= 10) {
        std::string tail = t.substr(t.size() - 10);
        for (char &c : tail) c = (char)std::tolower((unsigned char)c);
        if (tail == "!important") {
            return trimCssToken(t.substr(0, t.size() - 10));
        }
    }
    return t;
}

// Extracts a CSS color token from either a plain color value (`#313244`,
// `rgb(30, 30, 46)`, `steelblue`) or a border/background shorthand
// (`4px solid #cba6f7`). Returns empty if `transparent`/`none`/no color token.
std::string extractCssColorToken(const std::string &rawVal) {
    std::string v = stripCssImportant(rawVal);
    if (v.empty()) return "";

    // Check for rgb(...) / rgba(...) function token anywhere in the value.
    size_t rgbPos = v.find("rgb");
    if (rgbPos != std::string::npos && (rgbPos == 0 || std::isspace((unsigned char)v[rgbPos - 1]))) {
        size_t openP = v.find('(', rgbPos);
        size_t closeP = (openP == std::string::npos) ? std::string::npos : v.find(')', openP);
        if (closeP != std::string::npos) {
            return v.substr(rgbPos, closeP - rgbPos + 1);
        }
    }

    // Split whitespace-separated shorthand tokens and pick the color token.
    size_t i = 0;
    while (i < v.size()) {
        while (i < v.size() && std::isspace((unsigned char)v[i])) ++i;
        if (i >= v.size()) break;
        size_t start = i;
        while (i < v.size() && !std::isspace((unsigned char)v[i])) ++i;
        std::string tok = v.substr(start, i - start);
        std::string low = tok;
        for (char &c : low) c = (char)std::tolower((unsigned char)c);

        if (low == "none" || low == "transparent" || low == "inherit" || low == "initial" ||
            low == "solid" || low == "dashed" || low == "dotted" || low == "double" ||
            low == "groove" || low == "ridge" || low == "inset" || low == "outset" || low == "hidden") {
            continue;
        }
        if (tok[0] == '#' && (tok.size() == 4 || tok.size() == 7 || tok.size() == 9)) {
            return tok;
        }
        // Skip numeric lengths (`0`, `4px`, `0.25em`, `1pt`, etc.)
        if (std::isdigit((unsigned char)tok[0]) || tok[0] == '.') {
            continue;
        }
        if (std::isalpha((unsigned char)tok[0])) {
            return tok;
        }
    }
    return "";
}

int hexDigitVal(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

// Parses `#RGB`, `#RRGGBB`, or `rgb(r,g,b)` / `rgba(r,g,b,a)` into `0xFFRRGGBB`;
// returns true on success so callers keep their DEFAULT_CSS-derived ARGB when
// encountering an unrecognized named CSS color.
bool tryParseCssColorArgb(const std::string &colorStr, uint32_t &outArgb) {
    std::string s = trimCssToken(colorStr);
    if (s.empty()) return false;
    if (s[0] == '#') {
        if (s.size() == 4) {
            int r = hexDigitVal(s[1]), g = hexDigitVal(s[2]), b = hexDigitVal(s[3]);
            if (r >= 0 && g >= 0 && b >= 0) {
                uint32_t rr = (uint32_t)(r * 17), gg = (uint32_t)(g * 17), bb = (uint32_t)(b * 17);
                outArgb = 0xff000000u | (rr << 16) | (gg << 8) | bb;
                return true;
            }
        } else if (s.size() >= 7) {
            int r1 = hexDigitVal(s[1]), r2 = hexDigitVal(s[2]);
            int g1 = hexDigitVal(s[3]), g2 = hexDigitVal(s[4]);
            int b1 = hexDigitVal(s[5]), b2 = hexDigitVal(s[6]);
            if (r1 >= 0 && r2 >= 0 && g1 >= 0 && g2 >= 0 && b1 >= 0 && b2 >= 0) {
                uint32_t rr = (uint32_t)((r1 << 4) | r2);
                uint32_t gg = (uint32_t)((g1 << 4) | g2);
                uint32_t bb = (uint32_t)((b1 << 4) | b2);
                outArgb = 0xff000000u | (rr << 16) | (gg << 8) | bb;
                return true;
            }
        }
        return false;
    }
    if (s.compare(0, 3, "rgb") == 0) {
        size_t openP = s.find('(');
        size_t closeP = s.find(')');
        if (openP != std::string::npos && closeP != std::string::npos && closeP > openP) {
            std::string args = s.substr(openP + 1, closeP - openP - 1);
            int comps[3] = {0, 0, 0};
            size_t p = 0;
            for (int k = 0; k < 3; ++k) {
                size_t comma = args.find(',', p);
                std::string part = trimCssToken(args.substr(p, (comma == std::string::npos ? args.size() : comma) - p));
                char *ep = nullptr;
                long v = std::strtol(part.c_str(), &ep, 10);
                if (ep == part.c_str()) return false;
                if (v < 0) v = 0;
                if (v > 255) v = 255;
                comps[k] = (int)v;
                if (comma == std::string::npos && k < 2) return false;
                p = comma + 1;
            }
            outArgb = 0xff000000u | ((uint32_t)comps[0] << 16) | ((uint32_t)comps[1] << 8) | (uint32_t)comps[2];
            return true;
        }
    }
    return false;
}

// Extracts the first positive pixel length token (e.g. `4px` inside
// `4px solid #58a6ff` or `12px`) into `outPx`; returns true if parsed.
bool tryParseFirstPxLength(const std::string &rawVal, double maxAllowed, double &outPx) {
    std::string v = stripCssImportant(rawVal);
    size_t i = 0;
    while (i < v.size()) {
        while (i < v.size() && std::isspace((unsigned char)v[i])) ++i;
        if (i >= v.size()) break;
        size_t start = i;
        while (i < v.size() && !std::isspace((unsigned char)v[i])) ++i;
        std::string tok = v.substr(start, i - start);
        if (std::isdigit((unsigned char)tok[0]) || tok[0] == '.') {
            char *ep = nullptr;
            double num = std::strtod(tok.c_str(), &ep);
            if (ep != tok.c_str() && num >= 0.0 && num <= maxAllowed) {
                std::string unit = trimCssToken(std::string(ep));
                for (char &c : unit) c = (char)std::tolower((unsigned char)c);
                if (unit.empty() || unit == "px") {
                    outPx = num;
                    return true;
                }
            }
        }
    }
    return false;
}

// Rewrites sub-100% relative `font-size` declarations (`85%`, `0.9em`,
// `0.85rem`) into CSS keyword sizes (`small` / `x-small`) inside the embedded
// `<style>` block. QTextHtmlImporter drops `%` and `< 1em` font sizes back to
// base size (ratio 1.000), whereas it maps `small` to `FontSizeAdjustment = -1`
// (~84.6% of body text, scaling proportionally with Ctrl+wheel zoom) and
// WebKitGTK renders `small` at ~83.3% (matching `85%`).
std::string normalizeSubUnitFontSizesForQt(const std::string &css) {
    std::string out;
    out.reserve(css.size());
    size_t i = 0;
    while (i < css.size()) {
        size_t braceOpen = css.find('{', i);
        if (braceOpen == std::string::npos) {
            out.append(css, i, std::string::npos);
            break;
        }
        size_t braceClose = css.find('}', braceOpen + 1);
        if (braceClose == std::string::npos) {
            out.append(css, i, std::string::npos);
            break;
        }
        out.append(css, i, braceOpen + 1 - i);
        std::string decls = css.substr(braceOpen + 1, braceClose - braceOpen - 1);

        size_t dPos = 0;
        while (dPos < decls.size()) {
            size_t semi = decls.find(';', dPos);
            bool hasSemi = (semi != std::string::npos);
            if (!hasSemi) semi = decls.size();
            std::string decl = decls.substr(dPos, semi - dPos);
            dPos = semi + 1;

            size_t colon = decl.find(':');
            bool replaced = false;
            if (colon != std::string::npos && trimCssToken(decl.substr(0, colon)) == "font-size") {
                std::string rawVal = decl.substr(colon + 1);
                bool hasImportant = (rawVal.find("!important") != std::string::npos);
                std::string cleanVal = stripCssImportant(rawVal);
                char *endPtr = nullptr;
                double num = std::strtod(cleanVal.c_str(), &endPtr);
                if (endPtr != cleanVal.c_str() && num > 0.0) {
                    std::string unit = trimCssToken(std::string(endPtr));
                    for (char &c : unit) c = (char)std::tolower((unsigned char)c);
                    const char *kw = nullptr;
                    if (unit == "%" && num < 98.0) {
                        kw = (num < 78.0) ? "x-small" : "small";
                    } else if ((unit == "em" || unit == "rem") && num < 0.98) {
                        kw = (num < 0.78) ? "x-small" : "small";
                    }
                    if (kw) {
                        out += decl.substr(0, colon + 1) + " " + kw + (hasImportant ? " !important" : "");
                        if (hasSemi) out += ';';
                        replaced = true;
                    }
                }
            }
            if (!replaced) {
                out += decl;
                if (hasSemi) out += ';';
            }
        }
        out += '}';
        i = braceClose + 1;
    }
    return out;
}

struct ResolvedCssTheme {
    std::string sanitizedCss;
    std::string bodyBg;
    std::string bodyFg;
    uint32_t bodyBgArgb = 0;
    uint32_t bodyFgArgb = 0;
    double bodyPaddingPx = 0.0;
    std::string preBg;
    int codeblockPaddingPx = 0;
    int codeblockMarginTopPx = 0;
    int codeblockMarginBottomPx = 0;
    std::string hrColor;
    std::string quoteBarColor;
    int quoteBarWidthPx = 0;
    int quoteGapPx = 0;
    int quoteCellPaddingPx = 0;
    std::string evenRowBg;
    std::string footnotesFontSize;
};

// Preprocesses raw CSS text into a `<style>`-safe stylesheet (comment-stripped,
// `:nth-child(2n)` -> `even`, sub-100% `font-size` -> `small`) and overlays
// every theme property it defines onto `theme`. Within a single stylesheet
// layer, theme-scoped `body.theme-*` rules outrank unscoped base rules; across
// layers, calling this first on `DEFAULT_CSS` and then on an active on-disk
// CSS file guarantees `DEFAULT_CSS` is the single hardcoded source of truth
// while an existing file always wins on every rule it defines.
std::string applyCssLayer(ResolvedCssTheme &theme, const std::string &rawCss, bool darkMode) {
    std::string css = stripCssComments(rawCss);
    replaceAll(css, ":nth-child(2n+1)", ":nth-child(odd)");
    replaceAll(css, ":nth-child(2n)", ":nth-child(even)");
    css = normalizeSubUnitFontSizesForQt(css);

    const std::string activeTheme = darkMode ? "body.theme-dark" : "body.theme-light";
    const std::string inactiveTheme = darkMode ? "body.theme-light" : "body.theme-dark";

    int bodyBgScore = 0, bodyFgScore = 0, bodyPadScore = 0;
    int preBgScore = 0, codePadScore = 0, codeMTopScore = 0, codeMBotScore = 0;
    int hrScore = 0, quoteColorScore = 0, quoteWidthScore = 0, quoteGapScore = 0, quotePadScore = 0;
    int evenRowScore = 0;

    size_t i = 0;
    while (i < css.size()) {
        size_t braceOpen = css.find('{', i);
        if (braceOpen == std::string::npos) break;
        size_t braceClose = css.find('}', braceOpen + 1);
        if (braceClose == std::string::npos) break;

        std::string selectorList = css.substr(i, braceOpen - i);
        std::string decls = css.substr(braceOpen + 1, braceClose - braceOpen - 1);
        i = braceClose + 1;

        size_t sPos = 0;
        while (sPos <= selectorList.size()) {
            size_t comma = selectorList.find(',', sPos);
            std::string rawSel = selectorList.substr(sPos, (comma == std::string::npos ? selectorList.size() : comma) - sPos);
            sPos = (comma == std::string::npos) ? (selectorList.size() + 1) : (comma + 1);

            std::string sel = normalizeSelectorWhitespace(rawSel);
            if (sel.empty() || sel.find(inactiveTheme) != std::string::npos) continue;

            int score = (sel.find(activeTheme) != std::string::npos) ? 2 : 1;
            bool isBody = (sel == "body" || sel == activeTheme);
            bool isPre = (sel == "pre" || sel == "table.codeblock" ||
                          sel == activeTheme + " pre" || sel == activeTheme + " table.codeblock");
            bool isCodeTable = (sel == "table.codeblock" || sel == activeTheme + " table.codeblock");
            bool isCodeTd = (sel == "table.codeblock td" || sel == activeTheme + " table.codeblock td");
            bool isHr = (sel == "hr" || sel == activeTheme + " hr");
            bool isQuote = (sel == "blockquote" || sel == "table.blockquote" ||
                            sel == activeTheme + " blockquote" || sel == activeTheme + " table.blockquote");
            bool isQuoteTd = (sel == "table.blockquote td" || sel == activeTheme + " table.blockquote td");
            bool isEvenRow = (sel.find(":nth-child(even)") != std::string::npos);
            bool isFootnotesList = (sel == "ol.footnotes" || sel == ".footnotes");

            if (!isBody && !isPre && !isCodeTable && !isCodeTd && !isHr &&
                !isQuote && !isQuoteTd && !isEvenRow && !isFootnotesList) continue;

            size_t dPos = 0;
            while (dPos < decls.size()) {
                size_t semi = decls.find(';', dPos);
                if (semi == std::string::npos) semi = decls.size();
                std::string decl = decls.substr(dPos, semi - dPos);
                dPos = semi + 1;

                size_t colon = decl.find(':');
                if (colon == std::string::npos) continue;
                std::string prop = trimCssToken(decl.substr(0, colon));
                for (char &c : prop) c = (char)std::tolower((unsigned char)c);
                std::string val = decl.substr(colon + 1);

                if (isBody) {
                    if ((prop == "background-color" || prop == "background") && score >= bodyBgScore) {
                        std::string c = extractCssColorToken(val);
                        if (!c.empty()) {
                            theme.bodyBg = c;
                            tryParseCssColorArgb(c, theme.bodyBgArgb);
                            bodyBgScore = score;
                        }
                    } else if (prop == "color" && score >= bodyFgScore) {
                        std::string c = extractCssColorToken(val);
                        if (!c.empty()) {
                            theme.bodyFg = c;
                            tryParseCssColorArgb(c, theme.bodyFgArgb);
                            bodyFgScore = score;
                        }
                    } else if (prop == "padding" && score >= bodyPadScore) {
                        double px = 0.0;
                        if (tryParseFirstPxLength(val, 200.0, px)) {
                            theme.bodyPaddingPx = px;
                            bodyPadScore = score;
                        }
                    }
                }
                if (isPre && (prop == "background-color" || prop == "background") && score >= preBgScore) {
                    std::string c = extractCssColorToken(val);
                    if (!c.empty()) { theme.preBg = c; preBgScore = score; }
                }
                if (isCodeTable) {
                    double px = 0.0;
                    if (prop == "margin-top" && score >= codeMTopScore && tryParseFirstPxLength(val, 200.0, px)) {
                        theme.codeblockMarginTopPx = (int)(px + 0.5);
                        codeMTopScore = score;
                    } else if (prop == "margin-bottom" && score >= codeMBotScore && tryParseFirstPxLength(val, 200.0, px)) {
                        theme.codeblockMarginBottomPx = (int)(px + 0.5);
                        codeMBotScore = score;
                    } else if (prop == "margin" && tryParseFirstPxLength(val, 200.0, px)) {
                        if (score >= codeMTopScore) { theme.codeblockMarginTopPx = (int)(px + 0.5); codeMTopScore = score; }
                        if (score >= codeMBotScore) { theme.codeblockMarginBottomPx = (int)(px + 0.5); codeMBotScore = score; }
                    }
                }
                if (isCodeTd && prop == "padding" && score >= codePadScore) {
                    double px = 0.0;
                    if (tryParseFirstPxLength(val, 200.0, px)) {
                        theme.codeblockPaddingPx = (int)(px + 0.5);
                        codePadScore = score;
                    }
                }
                if (isHr && (prop == "background-color" || prop == "background" ||
                             prop == "border-color" || prop == "border-top-color" ||
                             prop == "border-top" || prop == "border" || prop == "color") && score >= hrScore) {
                    std::string c = extractCssColorToken(val);
                    if (!c.empty()) { theme.hrColor = c; hrScore = score; }
                }
                if (isQuote) {
                    if ((prop == "border-left-color" || prop == "border-left" || prop == "border-color") && score >= quoteColorScore) {
                        std::string c = extractCssColorToken(val);
                        if (!c.empty()) { theme.quoteBarColor = c; quoteColorScore = score; }
                    }
                    if ((prop == "border-left-width" || prop == "border-left") && score >= quoteWidthScore) {
                        double px = 0.0;
                        if (tryParseFirstPxLength(val, 100.0, px)) {
                            theme.quoteBarWidthPx = (int)(px + 0.5);
                            quoteWidthScore = score;
                        }
                    }
                    if (prop == "padding-left" && score >= quoteGapScore) {
                        double px = 0.0;
                        if (tryParseFirstPxLength(val, 200.0, px)) {
                            theme.quoteGapPx = (int)(px + 0.5);
                            quoteGapScore = score;
                        }
                    }
                }
                if (isQuoteTd && prop == "padding" && score >= quotePadScore) {
                    double px = 0.0;
                    if (tryParseFirstPxLength(val, 200.0, px)) {
                        theme.quoteCellPaddingPx = (int)(px + 0.5);
                        quotePadScore = score;
                    }
                }
                if (isEvenRow && (prop == "background-color" || prop == "background") && score >= evenRowScore) {
                    std::string c = extractCssColorToken(val);
                    if (!c.empty()) { theme.evenRowBg = c; evenRowScore = score; }
                }
                if (isFootnotesList && prop == "font-size") {
                    theme.footnotesFontSize = stripCssImportant(val);
                }
            }
        }
    }
    return css;
}

ResolvedCssTheme resolveCssTheme(const ActiveCssSource &activeSource, bool darkMode) {
    ResolvedCssTheme theme;
    // 1. Seed every property exclusively from DEFAULT_CSS (single source of truth).
    std::string activeCss = applyCssLayer(theme, DEFAULT_CSS, darkMode);

    // 2. If an existing CSS file was loaded from disk, overlay its rules so the
    //    existing file always wins, while any property omitted by a partial
    //    custom stylesheet inherits its fallback from DEFAULT_CSS above.
    if (activeSource.isCustomOrOnDisk) {
        theme.footnotesFontSize.clear();
        activeCss = applyCssLayer(theme, activeSource.css, darkMode);
    }

    // Structural resets for our HTML `<table>` workarounds: prevent generic
    // `table td` borders from bleeding onto blockquote/codeblock/figure wrapper
    // tables, and suppress CSS `border-left`/`padding-left` on `table.blockquote`
    // so WebKitGTK doesn't duplicate the accent bar / gap cells.
    activeCss += "\ntable.blockquote { border-left-width: 0px; border-left-style: none; padding-left: 0; }\n"
                 "body.theme-light table.blockquote td, body.theme-dark table.blockquote td,"
                 " body.theme-light table.codeblock td, body.theme-dark table.codeblock td,"
                 " body.theme-light table.figure td, body.theme-dark table.figure td {"
                 " border-width: 0px; border-style: none; }\n"
                 "table.codeblock td { padding: " + std::to_string(theme.codeblockPaddingPx) + "px; }\n"
                 "table.figure td { padding: 0; }\n";
    if (!theme.footnotesFontSize.empty()) {
        activeCss += "ol.footnotes li { font-size: " + theme.footnotesFontSize + "; }\n";
    }

    theme.sanitizedCss = std::move(activeCss);
    return theme;
}

// Applies HTML attributes that QTextDocument's HTML/CSS importer requires on
// md4c's plain `<table>...</table>` output (runs BEFORE blockquote/pre are
// converted into structural `<table class="...">` wrappers):
//  - `<table width="100%">`: QTextHtmlImporter ignores CSS `table { width: 100%; }`
//    and only creates a PercentageLength(100) table from the HTML attribute.
//  - `<tr bgcolor="...">` on even rows: md4c numbers `nth-child` across
//    `<tbody>` rows (row 1 = odd, row 2 = even, ...), which QTextDocument
//    does not match via CSS `:nth-child(even)`.
std::string enhanceMarkdownTablesForQt(const std::string &htmlIn, const std::string &evenRowBg) {
    std::string out;
    out.reserve(htmlIn.size() + 128);
    size_t pos = 0;
    while (pos < htmlIn.size()) {
        size_t tableStart = htmlIn.find("<table>", pos);
        if (tableStart == std::string::npos) {
            out.append(htmlIn, pos, std::string::npos);
            break;
        }
        out.append(htmlIn, pos, tableStart - pos);
        size_t tableEnd = htmlIn.find("</table>", tableStart + 7);
        if (tableEnd == std::string::npos) {
            out.append(htmlIn, tableStart, std::string::npos);
            break;
        }

        out += "<table width=\"100%\">";
        std::string inner = htmlIn.substr(tableStart + 7, tableEnd - (tableStart + 7));
        size_t tbodyStart = inner.find("<tbody>");
        size_t tbodyEnd = (tbodyStart == std::string::npos) ? std::string::npos : inner.find("</tbody>", tbodyStart + 7);
        if (tbodyStart == std::string::npos || tbodyEnd == std::string::npos || evenRowBg.empty()) {
            out += inner;
        } else {
            out.append(inner, 0, tbodyStart + 7);
            size_t rowSearch = tbodyStart + 7;
            int rowIndex = 0;
            while (rowSearch < tbodyEnd) {
                size_t trPos = inner.find("<tr>", rowSearch);
                if (trPos == std::string::npos || trPos >= tbodyEnd) {
                    out.append(inner, rowSearch, tbodyEnd - rowSearch);
                    break;
                }
                out.append(inner, rowSearch, trPos - rowSearch);
                ++rowIndex;
                if (rowIndex % 2 == 0) {
                    out += "<tr bgcolor=\"" + evenRowBg + "\">";
                } else {
                    out += "<tr>";
                }
                rowSearch = trPos + 4;
            }
            out.append(inner, tbodyEnd, std::string::npos);
        }
        out += "</table>";
        pos = tableEnd + 8;
    }
    return out;
}

std::string postProcessHtml(const std::string &rawHtml, bool darkMode, const ResolvedCssTheme &theme) {
    std::string html = enhanceMarkdownTablesForQt(rawHtml, theme.evenRowBg);

    // md4c-html renders a standalone `![alt](src)` image as `<p><img
    // .../></p>` with no other markup, and QTextDocument reserves the
    // body stylesheet's full line-height (1.6x) worth of extra blank
    // space below it, same as the diagram/equation figures already
    // worked around in renderDiagramImgTag/renderVegaLiteImgTag/
    // replaceMathTags above (see the comments there for why). Only
    // paragraphs that open directly on an <img> are touched here, so a
    // paragraph mixing text and an inline image keeps its normal
    // line-height. Centered to match injectPlainImageSizes()'s (see
    // plugin_qt6.cpp) "smaller than the pane: show at original size,
    // centered" rule -- without this a standalone image sits flush left
    // like ordinary text.
    replaceAll(html, "<p><img", "<p align=\"center\" style=\"line-height:1;\"><img");

    // Structural HTML wrappers only -- every color and dimension comes from CSS
    // (`theme`, seeded from DEFAULT_CSS and overridden by any on-disk CSS file).
    const std::string quotePadStr = std::to_string(theme.quoteCellPaddingPx);
    const std::string quoteBarWStr = std::to_string(theme.quoteBarWidthPx);
    const std::string quoteGapWStr = std::to_string(theme.quoteGapPx);
    const std::string codePadStr = std::to_string(theme.codeblockPaddingPx);
    const std::string codeMarginStyle =
        "margin-top: " + std::to_string(theme.codeblockMarginTopPx) +
        "px; margin-bottom: " + std::to_string(theme.codeblockMarginBottomPx) + "px;";

    std::string blockquoteOpen =
        "<table border=\"0\" class=\"blockquote\" width=\"100%\" cellspacing=\"0\" cellpadding=\"" + quotePadStr + "\">"
        "<tr><td width=\"" + quoteBarWStr + "\" bgcolor=\"" + theme.quoteBarColor + "\" style=\"padding: 0;\"></td>"
        "<td width=\"" + quoteGapWStr + "\" style=\"padding: 0;\"></td><td>";
    std::string preOpen =
        "<table border=\"0\" class=\"codeblock\" width=\"100%\" cellspacing=\"0\" cellpadding=\"" + codePadStr +
        "\" bgcolor=\"" + theme.preBg + "\" style=\"" + codeMarginStyle + "\"><tr><td bgcolor=\"" + theme.preBg +
        "\"><pre style=\"background-color:" + theme.preBg + "; margin:0; padding:0; white-space:pre-wrap; word-wrap:break-word;\">";
    std::string preClassOpen =
        "<table border=\"0\" class=\"codeblock\" width=\"100%\" cellspacing=\"0\" cellpadding=\"" + codePadStr +
        "\" bgcolor=\"" + theme.preBg + "\" style=\"" + codeMarginStyle + "\"><tr><td bgcolor=\"" + theme.preBg +
        "\"><pre style=\"background-color:" + theme.preBg + "; margin:0; padding:0; white-space:pre-wrap; word-wrap:break-word;\" class=";

    replaceAll(html, "<blockquote>", blockquoteOpen);
    replaceAll(html, "<pre>", preOpen);
    replaceAll(html, "<pre class=", preClassOpen);

    replaceAll(html, "</blockquote>", "</td></tr></table>");
    replaceAll(html, "</pre>", "</pre></td></tr></table>");

    std::string hrReplacement = "<hr color=\"" + theme.hrColor + "\" size=\"2\" style=\"background-color:" + theme.hrColor + ";\" />";
    replaceAll(html, "<hr />", hrReplacement);
    replaceAll(html, "<hr>", hrReplacement);

    // A <hr> as literally the FIRST block in the whole document doesn't
    // paint in the print path -- confirmed against a real print: a file
    // opening with a bare `***` shows no rule above its first line, while
    // every later <hr> in the same document (light theme, so this isn't
    // the dark-palette theory from before) renders fine. Print draws page
    // 0 from a clip rect whose top edge is exactly y=0 (see
    // printDocument() in plugin_qt6.cpp); an element sitting flush
    // against that same y=0 boundary with nothing above it to anchor
    // against apparently doesn't get painted -- on-screen rendering never
    // clips to a page rect at all, so it has no such edge case. Giving it
    // a zero-visible-height paragraph to sit below instead of directly at
    // the clip boundary sidesteps that without touching the clip/paint
    // logic itself.
    {
        size_t firstTag = html.find_first_not_of(" \t\r\n");
        if (firstTag != std::string::npos && html.compare(firstTag, 3, "<hr") == 0) {
            html.insert(firstTag, "<p style=\"margin:0;padding:0;line-height:1px;\">&nbsp;</p>");
        }
    }

    std::string bodyClass = darkMode ? "theme-dark" : "theme-light";
    return "<!DOCTYPE html><html><head><style>" + theme.sanitizedCss + "</style></head><body class=\"" + bodyClass + "\">" + html + "</body></html>";
}

// md4c has no concept of Pandoc/PHP-Markdown-Extra style footnotes: a
// `[^label]` inline reference plus a `[^label]: definition text` elsewhere
// (usually grouped under the document's own "References" heading) are both
// CommonMark-illegal syntax that md4c-html passes through completely
// untouched as literal text -- e.g. a manually-numbered References section
// written that way renders as broken raw "[^13]: Some Source, ..." text
// instead of numbered, clickable citations. No std::regex here -- same
// hand-written-scanner approach as findNextCodeBlock() above, for the same
// confirmed-live libstdc++ locale-facet crash reason.
struct FootnoteDef { std::string label, contentHtml; };
struct FootnoteDefMatch { size_t start, end; std::vector<FootnoteDef> defs; };

// True if `html[pos]` starts a "[^label]: " marker, and if so fills
// `labelEnd`/`markerEnd` with the position just past the label's "]" and
// just past the following ": ". A bare "[^" not immediately followed by
// "]: " is just incidental text, not a footnote marker.
bool matchFootnoteMarker(const std::string &html, size_t pos, size_t &labelEnd, size_t &markerEnd, std::string &label) {
    if (html.compare(pos, 2, "[^") != 0) return false;
    size_t labelStart = pos + 2;
    size_t end = html.find(']', labelStart);
    if (end == std::string::npos) return false;
    std::string lbl = html.substr(labelStart, end - labelStart);
    if (lbl.empty() || lbl.find('[') != std::string::npos || lbl.find(' ') != std::string::npos) return false;
    size_t afterLabel = end + 1;
    if (afterLabel + 1 >= html.size() || html[afterLabel] != ':' || html[afterLabel + 1] != ' ') return false;
    labelEnd = end;
    markerEnd = afterLabel + 2;
    label = std::move(lbl);
    return true;
}

// Splits one paragraph's inner text into one or more `[^label]: content`
// definitions. Needed because CommonMark joins consecutive non-blank
// source lines with no blank line between them into a SINGLE paragraph
// (a soft line break becomes a plain space, not a new paragraph) -- an
// extremely common way to write a References list, e.g.:
//   [^1]: Some Source, ...
//   [^2]: Another Source, ...
// with no blank line separating the two collapses into one giant <p>
// containing both definitions run together, not two separate <p>s. Each
// definition here runs until the next "[^label]: " marker found in the
// same paragraph, or the paragraph's end, whichever comes first.
void splitFootnoteDefs(const std::string &inner, std::vector<FootnoteDef> &out) {
    size_t labelEnd, markerEnd;
    std::string label;
    if (!matchFootnoteMarker(inner, 0, labelEnd, markerEnd, label)) return;
    size_t contentStart = markerEnd;

    while (true) {
        size_t nextMarkerPos = std::string::npos;
        size_t searchPos = contentStart;
        std::string nextLabel;
        size_t nLabelEnd, nMarkerEnd;
        while (true) {
            size_t candidate = inner.find("[^", searchPos);
            if (candidate == std::string::npos) break;
            if (matchFootnoteMarker(inner, candidate, nLabelEnd, nMarkerEnd, nextLabel)) {
                nextMarkerPos = candidate;
                break;
            }
            searchPos = candidate + 2;
        }

        size_t contentEnd = (nextMarkerPos == std::string::npos) ? inner.size() : nextMarkerPos;
        std::string content = inner.substr(contentStart, contentEnd - contentStart);
        // Trim the single trailing space CommonMark's soft-break-as-space
        // rule leaves right before the next marker.
        while (!content.empty() && content.back() == ' ') content.pop_back();
        out.push_back({label, content});

        if (nextMarkerPos == std::string::npos) break;
        label = std::move(nextLabel);
        contentStart = nMarkerEnd;
    }
}

// Finds the next `<p>[^label]: ...</p>` footnote-definition paragraph
// at/after `from` and splits it into however many definitions it actually
// contains (see splitFootnoteDefs).
bool findNextFootnoteDef(const std::string &html, size_t from, FootnoteDefMatch &out) {
    static const std::string openPrefix = "<p>[^";
    while (true) {
        size_t openPos = html.find(openPrefix, from);
        if (openPos == std::string::npos) return false;
        size_t innerStart = openPos + 3; // skip "<p>", leave the "[^..." for matchFootnoteMarker
        size_t labelEnd, markerEnd;
        std::string label;
        if (!matchFootnoteMarker(html, innerStart, labelEnd, markerEnd, label)) { from = openPos + openPrefix.size(); continue; }

        static const std::string closeTag = "</p>";
        size_t closePos = html.find(closeTag, markerEnd);
        if (closePos == std::string::npos) return false;

        out.start = openPos;
        out.end = closePos + closeTag.size();
        out.defs.clear();
        splitFootnoteDefs(html.substr(innerStart, closePos - innerStart), out.defs);
        return true;
    }
}

// Replaces every `[^label]` inline reference with a superscript anchor --
// only for a label that has a matching definition, so incidental literal
// "[^...]" text elsewhere in the document is never touched.
std::string replaceFootnoteRefs(const std::string &htmlIn, const std::vector<FootnoteDef> &defs) {
    std::string out = htmlIn;
    for (const auto &def : defs) {
        std::string token = "[^" + def.label + "]";
        std::string replacement = "<sup><a href=\"#fn-" + def.label + "\" id=\"fnref-" +
            def.label + "\">" + def.label + "</a></sup>";
        size_t pos = 0;
        while ((pos = out.find(token, pos)) != std::string::npos) {
            out.replace(pos, token.size(), replacement);
            pos += replacement.size();
        }
    }
    return out;
}

// Strips every footnote-definition paragraph out of the document, converts
// remaining inline [^label] references into superscript links, and drops a
// generated numbered list of the definitions (each with a back-link to its
// first reference) in where the first definition used to be -- matching
// how kpartview's KDE-native markdownpart backend already renders the same
// syntax. Returns the input unchanged if the document uses no footnotes.
std::string processFootnotes(const std::string &htmlIn) {
    static const std::string kPlaceholder = "\x01""FOOTNOTES_LIST\x01";
    std::vector<FootnoteDef> defs;
    std::string body;
    size_t lastEnd = 0, searchFrom = 0;
    bool placedMarker = false;
    FootnoteDefMatch m;
    while (findNextFootnoteDef(htmlIn, searchFrom, m)) {
        body.append(htmlIn, lastEnd, m.start - lastEnd);
        if (!placedMarker) { body += kPlaceholder; placedMarker = true; }
        for (auto &def : m.defs) defs.push_back(std::move(def));
        lastEnd = m.end;
        searchFrom = m.end;
    }
    body.append(htmlIn, lastEnd, std::string::npos);

    if (defs.empty()) return htmlIn;

    body = replaceFootnoteRefs(body, defs);

    std::string list = "<ol class=\"footnotes\">";
    for (const auto &def : defs) {
        list += "<li id=\"fn-" + def.label + "\">" + def.contentHtml +
            " <a href=\"#fnref-" + def.label + "\">&#8617;</a></li>";
    }
    list += "</ol>";

    size_t markerPos = body.find(kPlaceholder);
    if (markerPos != std::string::npos) body.replace(markerPos, kPlaceholder.size(), list);
    return body;
}

std::string renderMarkdown(const std::string &markdown, bool darkMode, const std::string &customCssPath, const std::string &mathFontClmPath) {
    ResolvedCssTheme theme = resolveCssTheme(resolveActiveCssSource(customCssPath), darkMode);
    g_lastBodyPaddingPx = theme.bodyPaddingPx;
    g_lastBodyBgColor = theme.bodyBg;
    g_lastBodyFgColor = theme.bodyFg;
    g_lastBodyBgArgb = theme.bodyBgArgb;
    g_lastBodyFgArgb = theme.bodyFgArgb;

    std::string html = parseMarkdownToHtml(markdown);
    html = processFootnotes(html);
    html = replaceDiagramBlocks(html, darkMode, customCssPath, theme.bodyFgArgb, mathFontClmPath);
    html = replaceMathTags(html, theme.bodyFgArgb, mathFontClmPath);
    std::string result = postProcessHtml(html, darkMode, theme);
    return result;
}

// Sanitizes a font display name ("IBM Plex Math") into a filesystem-safe
// stem ("IBM_Plex_Math") for the .otf/.clm files self-seeded under it.
std::string sanitizeFontFileStem(const std::string &name) {
    std::string out;
    out.reserve(name.size());
    for (char c : name) out += (c == ' ') ? '_' : c;
    return out;
}

std::string mathFontsDir() {
    return homeDir() + "/.config/doublecmd/markdownview_fonts";
}

} // namespace

// Vendored MicroTeX is upstream's "openmath" branch (github.com/
// NanoMichael/MicroTeX/tree/openmath), NOT master -- confirmed live that
// master has zero code reading a .clm file at all (only a leftover,
// unwired otf2clm.py conversion script), despite a 2021 discussion
// announcing this exact feature ("uni-math": arbitrary OpenType math
// fonts via a one-time otf2clm conversion). The real implementation only
// ever landed on this separate, still-actively-maintained
// (last commit Aug 2024) branch. Confirmed working end-to-end before
// adopting it: built platform/qt and platform/cairo cleanly against this
// project's real toolchain, then test-rendered a real formula through
// each of the 8 embedded fonts below and visually verified every one.
void init() {
    static bool microtex_initialized = false;
    if (microtex_initialized) return;
    microtex_initialized = true;

    std::string fontsDir = mathFontsDir();
    std::vector<LatexFontEntry> fonts;
    std::set<std::string> knownStems;

    // Embedded fonts: self-seed each to disk once (MicroTeX's FontSrcFile
    // needs a real .otf file path -- see latex_render_qt.cpp/
    // latex_render_cairo.cpp), same idea as markdownview.css seeding
    // itself into the config dir. Written once; every subsequent init()
    // in a later process just finds the existing files via fileExists().
    for (const auto &font : MarkdownEngine::embeddedFonts()) {
        std::string stem = sanitizeFontFileStem(font.name);
        std::string otfPath = fontsDir + "/" + stem + ".otf";
        std::string clmPath = fontsDir + "/" + stem + ".clm1";
        if (!fileExists(otfPath)) {
            writeFileUtf8(otfPath, std::string(reinterpret_cast<const char *>(font.otfData), font.otfSize));
        }
        if (!fileExists(clmPath)) {
            writeFileUtf8(clmPath, std::string(reinterpret_cast<const char *>(font.clmData), font.clmSize));
        }
        fonts.push_back({font.name, otfPath, clmPath});
        knownStems.insert(stem);
    }

    // Auto-discovery: any *.otf with a same-stem *.clm1 dropped into the
    // fonts dir by hand (or pointed at via a symlink) that isn't one of
    // the embedded fonts above shows up as a selectable font too, no ini
    // editing or rebuild needed.
    DIR *dir = opendir(fontsDir.c_str());
    if (dir) {
        struct dirent *entry;
        while ((entry = readdir(dir)) != nullptr) {
            std::string name(entry->d_name);
            static const std::string ext = ".otf";
            if (name.size() <= ext.size() || name.compare(name.size() - ext.size(), ext.size(), ext) != 0)
                continue;
            std::string stem = name.substr(0, name.size() - ext.size());
            if (knownStems.count(stem)) continue;
            std::string otfPath = fontsDir + "/" + name;
            std::string clmPath = fontsDir + "/" + stem + ".clm1";
            if (!fileExists(clmPath)) continue; // needs both halves
            fonts.push_back({stem, otfPath, clmPath});
            knownStems.insert(stem);
        }
        closedir(dir);
    }

    initLatexFonts(fonts);
    for (const auto &f : fonts) {
        if (!f.canonicalName.empty()) g_clmPathToCanonical[f.clmPath] = f.canonicalName;
    }
}

void setPluginConfigDir(const std::string &dir) {
    g_pluginConfigDir = dir;
}

void setDiagramEnabled(const std::string &kind, bool enabled) {
    if (kind == "mermaid") g_mermaidEnabled = enabled;
    else if (kind == "plantuml") g_plantUmlEnabled = enabled;
    else if (kind == "latex") g_latexEnabled = enabled;
}

void setDisplayScale(double scale) {
    // Clamped: a nonsense value here silently multiplies every render's
    // pixel budget. Same bounds VegaLite::setDisplayScale() applies.
    if (!(scale > 0.5 && scale <= 4.0)) return;
    g_displayScale = scale;
    // Forwarded so the local vl-convert renderer keeps sizing its own
    // output the same way. A no-op in the light build's stub, which is
    // fine -- there, figures go through the SVG path above instead.
    VegaLite::setDisplayScale(scale);
}

void setDiagramServiceUrl(const std::string &kind, const std::string &url) {
    if (kind == "mermaid") DiagramRender::setMermaidBaseUrl(url);
    else if (kind == "plantuml") DiagramRender::setPlantUmlBaseUrl(url);
    else if (kind == "vegalite") DiagramRender::setKrokiBaseUrl(url);
}

// Kept as the settings-facing name both plugin targets already call
// (see plugin_qt6.cpp / plugin_gtk3.cpp) even though there is only one
// figure renderer now: "off" still means "don't render figures at all",
// which is a real thing to want on a slow machine. Any other value
// enables rendering, so a legacy "cairo"/"auto" value keeps working.
void setChartRendererMode(const std::string &mode) {
    g_chartsEnabled = (mode != "off");
}

std::string getLastAutoResolvedCssPath() {
    return g_lastAutoResolvedCssPath;
}

double getLastBodyPaddingPx() {
    return g_lastBodyPaddingPx;
}

std::string getLastBodyBgColor() {
    return g_lastBodyBgColor;
}

std::string getLastBodyFgColor() {
    return g_lastBodyFgColor;
}

uint32_t getLastBodyBgArgb() {
    return g_lastBodyBgArgb;
}

uint32_t getLastBodyFgArgb() {
    return g_lastBodyFgArgb;
}

std::vector<MathFontInfo> availableMathFonts() {
    std::vector<MathFontInfo> fonts;
    std::string fontsDir = mathFontsDir();
    // Auto-discovery below matches by sanitized filename STEM (what the
    // embedded fonts were actually self-seeded to disk as, e.g.
    // "IBM_Plex_Math.otf"), not by display name -- otherwise every
    // embedded font's own seeded files look like a brand new discovered
    // font and each one is listed twice.
    std::set<std::string> knownStems;
    for (const auto &font : MarkdownEngine::embeddedFonts()) {
        std::string stem = sanitizeFontFileStem(font.name);
        fonts.push_back({font.name, fontsDir + "/" + stem + ".clm1"});
        knownStems.insert(stem);
    }
    DIR *dir = opendir(fontsDir.c_str());
    if (dir) {
        struct dirent *entry;
        while ((entry = readdir(dir)) != nullptr) {
            std::string name(entry->d_name);
            static const std::string ext = ".otf";
            if (name.size() <= ext.size() || name.compare(name.size() - ext.size(), ext.size(), ext) != 0)
                continue;
            std::string stem = name.substr(0, name.size() - ext.size());
            if (knownStems.count(stem)) continue;
            std::string clmPath = fontsDir + "/" + stem + ".clm1";
            if (!fileExists(clmPath)) continue;
            fonts.push_back({stem, clmPath});
            knownStems.insert(stem);
        }
        closedir(dir);
    }
    return fonts;
}

std::string renderFileToHtml(const std::string &filePath, bool darkMode, const std::string &customCssPath, const std::string &mathFontClmPath) {
    init();
    std::string content = readFileUtf8(filePath);
    std::string result = renderMarkdown(content, darkMode, customCssPath, mathFontClmPath);
    return result;
}

std::string renderTextToHtml(const std::string &markdownText, bool darkMode, const std::string &customCssPath, const std::string &mathFontClmPath) {
    init();
    return renderMarkdown(markdownText, darkMode, customCssPath, mathFontClmPath);
}

} // namespace MarkdownEngine
