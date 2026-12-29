#ifndef MARKDOWN_ENGINE_H
#define MARKDOWN_ENGINE_H

#include <cstdint>
#include <string>
#include <vector>

namespace MarkdownEngine {

/**
 * Initialize global sub-engines: MicroTeX (LaTeX math rendering), which on
 * its first call also self-seeds all 8 embedded math fonts to
 * ~/.config/doublecmd/markdownview_fonts/ (see embedded_fonts.h) and scans
 * that same directory for any additional hand-dropped-in font pairs.
 * Safe to call multiple times.
 */
void init();

/**
 * One selectable math font: a display name for UI labels, and the .clm1
 * file path that identifies it -- pass the latter as renderFileToHtml()/
 * renderTextToHtml()'s mathFontClmPath. Using the file path rather than a
 * name as the identifier sidesteps a real problem: MicroTeX registers each
 * font under a name it reads from the font file's own metadata (e.g.
 * "LatinModernMath-Regular"), which frequently isn't the same string as
 * the display name we'd otherwise show in a menu ("Latin Modern Math").
 * The clm path is unambiguous and is also exactly what a user would type
 * into the ini by hand to point at a font of their own.
 */
struct MathFontInfo {
    std::string displayName;
    std::string clmPath;
};

/**
 * Every math font available for selection: the 8 embedded fonts followed
 * by any auto-discovered ones found in the fonts dir (see init()).
 */
std::vector<MathFontInfo> availableMathFonts();

/**
 * Tell the engine which directory DC's DefaultIniName lives in, so the
 * CSS lookup chain's "plugin dir" candidate (markdownview.css) is anchored
 * to the location DC actually handed the plugin, rather than an
 * independently-guessed ~/.config/doublecmd/plugins/wlx path. Call once
 * from ListSetDefaultParams before any render call.
 */
void setPluginConfigDir(const std::string &dir);

/**
 * Enable/disable rendering for one diagram kind -- "mermaid", "plantuml",
 * or "latex". All default to enabled. Disabled means exactly what a
 * render failure already means for that kind: mermaid/plantuml fenced
 * blocks show as plain text (the raw code block); LaTeX math shows as
 * plain, unrendered text. Unrecognized kind names are a no-op. Call
 * before any render* call below; persists until changed again.
 */
void setDiagramEnabled(const std::string &kind, bool enabled);

/**
 * Base URL of the service that renders one diagram kind -- "mermaid"
 * (default "https://mermaid.ink"), "plantuml" (default
 * "http://www.plantuml.com/plantuml"), or "vegalite", which is a Kroki
 * base (default "https://kroki.io"). Point any of them at a self-hosted
 * instance to keep diagram sources inside your own network. An empty URL
 * or an unrecognized kind is a no-op. Call before any render* call below;
 * persists until changed again.
 *
 * "vegalite" is only consulted when the local vl-convert renderer is NOT
 * compiled in -- that build renders figures locally and never reaches the
 * network. The other two always go through their service.
 */
void setDiagramServiceUrl(const std::string &kind, const std::string &url);

/**
 * Physical pixels per logical pixel of the display the output is headed
 * for (a HiDPI screen is typically 2.0; clamped to 0.5..4.0, anything
 * else ignored). Diagram and figure images are rasterized at this
 * multiple of their logical size while still being DECLARED at logical
 * size in the HTML, so they map 1:1 onto device pixels.
 *
 * Getting this wrong is visible: an image rasterized at a different
 * factor than it is displayed at gets rescaled by the toolkit, and
 * QTextDocument does not smooth-scale image data, so a clean render
 * arrives on screen aliased. Call before any render* call below;
 * persists until changed again.
 */
void setDisplayScale(double scale);

/**
 * Whether ```vegalite blocks render at all -- "off" leaves them as plain
 * text, any other value renders them. Kept as a mode string rather than a
 * bool purely so existing ini files, which hold this under the legacy
 * `chart_renderer` key with values like "cairo" or "auto" from when this
 * selected between chart BACKENDS, keep working: every one of those still
 * means "render". Call before any render* call below; persists until
 * changed again.
 */
void setChartRendererMode(const std::string &mode);

/**
 * After a render call, returns the CSS file path the engine auto-resolved
 * to when customCssPath was empty or didn't point at an existing file
 * (i.e. it fell through to markdownview.css or ~/.config/markdownpart.css,
 * or just wrote a fresh markdownview.css). Empty if customCssPath itself
 * was used as-is. Callers should persist this back into their ini's
 * theme_file_path setting so the ini reflects what's actually in use.
 */
std::string getLastAutoResolvedCssPath();

/**
 * Body padding (in logical pixels) parsed from the `body { padding: ... }`
 * rule of the stylesheet most recently resolved by renderFileToHtml() /
 * renderTextToHtml() (defaults to 16.0 if the active CSS doesn't specify one).
 * WebKitGTK honors `body { padding: ... }` natively, whereas Qt's
 * QTextDocument ignores CSS padding on `<body>` and instead uses
 * QTextDocument::setDocumentMargin() (default 4px). Exposing the resolved
 * CSS value lets the Qt6 frontend mirror the active stylesheet's padding.
 */
double getLastBodyPaddingPx();

/**
 * Background and foreground color strings (e.g. "#0d1117", "#c9d1d9") parsed
 * from `body` / `body.theme-dark` / `body.theme-light` in the stylesheet most
 * recently resolved by renderFileToHtml() / renderTextToHtml() (falling back
 * to DEFAULT_CSS's light/dark colors when unspecified). Used by the Qt6
 * frontend to keep QPalette::Base/Window/Text/WindowText and full-bleed print
 * page fills in sync with custom CSS themes.
 */
std::string getLastBodyBgColor();
std::string getLastBodyFgColor();
uint32_t getLastBodyBgArgb();
uint32_t getLastBodyFgArgb();

/**
 * Parse a markdown file and render it to HTML string with inline LaTeX (MicroTeX)
 * images and embedded diagram SVGs/PNGs.
 *
 * @param filePath Path to the Markdown file.
 * @param darkMode Whether to apply dark mode styling.
 * @param customCssPath Optional path to a custom CSS stylesheet.
 * @param mathFontClmPath Optional path to a .clm1 font file (see
 * availableMathFonts() above, or point this at any .clm1/.otf pair of your
 * own -- e.g. one dropped into markdownview_fonts/ by hand, or anywhere
 * else on disk). Empty uses whichever font init() loaded first (Latin
 * Modern Math, the closest visual match to what MicroTeX rendered before
 * this feature existed). A path that doesn't resolve to a loadable font
 * (missing, not a valid math font, etc.) falls back to that same default
 * rather than failing the render -- exactly as if empty had been passed.
 * @return Formatted HTML string ready for display in QTextBrowser or WebKit.
 *
 * "Save Zoom" is NOT handled here -- confirmed live that a CSS `body {
 * font-size: N%; }` rule has zero effect on Qt's QTextDocument (measured
 * identical rendered text width at 50%/100%/182%). Each toolkit applies its
 * own persisted zoom afterwards via its own native zoom API instead
 * (QTextBrowser::zoomIn/zoomOut on Qt6, webkit_web_view_set_zoom_level on
 * GTK3) -- see reloadContent()/reloadContentNow() in the respective
 * plugin_*.cpp.
 */
std::string renderFileToHtml(const std::string& filePath, bool darkMode = false, const std::string& customCssPath = "", const std::string& mathFontClmPath = "");

/**
 * Render raw markdown string to HTML.
 */
std::string renderTextToHtml(const std::string& markdownText, bool darkMode = false, const std::string& customCssPath = "", const std::string& mathFontClmPath = "");

} // namespace MarkdownEngine

#endif // MARKDOWN_ENGINE_H
