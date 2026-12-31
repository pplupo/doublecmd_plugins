cmake_minimum_required(VERSION 3.16)
project(markdownview VERSION 0.3.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)
set(CMAKE_AUTOUIC ON)

set(CMAKE_POSITION_INDEPENDENT_CODE ON)

option(ENABLE_QT6 "Build the Qt6 markdownview plugin" ON)
option(ENABLE_GTK3 "Build the GTK3 markdownview plugin" ON)
# Embeds the vendored vl-convert binary (see 3rdparty/vl-convert/README.md)
# for rendering ```vegalite figure blocks. OFF drops ~84MB from the built
# .wlx and figures stop rendering entirely (the fenced block is left as
# plain text) -- figure rendering is a soft dependency, never a hard
# requirement.
option(ENABLE_VLCONVERT "Embed the vl-convert binary for Vega-Lite chart rendering" ON)
# Statically links supramark's mermaid-little / plantuml-little Rust
# archives (see 3rdparty/supramark/README.md), so Mermaid and PlantUML
# render in-process instead of at mermaid.ink / plantuml.com. Adds ~14MB.
# OFF keeps the current web behaviour.
#
# Unlike ENABLE_VLCONVERT, the archives are LINKED, not embedded-and-
# self-seeded: they are C ABI libraries rather than executables, so there
# is no binary to write out and exec.
option(ENABLE_LOCAL_DIAGRAMS "Statically link mermaid-little/plantuml-little for offline diagram rendering" OFF)

find_package(PkgConfig REQUIRED)
pkg_check_modules(CAIRO REQUIRED cairo)
pkg_check_modules(RSVG REQUIRED librsvg-2.0)

include(FetchContent)

# Embeds a binary file as a `const unsigned char <SYMBOL>[]` + `const size_t
# <SYMBOL>_size` pair, generated once at configure time (benchmarked: ~0.1-
# 0.8s per file at our sizes, negligible) rather than needing any external
# tool (ld -b binary, a Python script, etc.). Used for the 8 embedded math
# fonts (see src/core/embedded_fonts.h) -- baked directly into the compiled
# .wlx and self-seeded to disk on first use (MicroTeX's FontSrcFile needs a
# real .otf file path; see markdown_engine.cpp's font registry), so a math
# font choice survives the single-file "copy the .wlx" install convention
# every other plugin here already relies on -- no companion folder needed.
function(embed_binary_resource SRC_FILE SYMBOL OUT_CPP_VAR)
    file(READ "${SRC_FILE}" _hex HEX)
    string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," _arr "${_hex}")
    string(LENGTH "${_hex}" _hexlen)
    math(EXPR _size "${_hexlen} / 2")
    set(_out "${CMAKE_CURRENT_BINARY_DIR}/embedded/${SYMBOL}.cpp")
    file(WRITE "${_out}" "#include <cstddef>\nextern const unsigned char ${SYMBOL}[] = {${_arr}};\nextern const size_t ${SYMBOL}_size = ${_size};\n")
    set(${OUT_CPP_VAR} "${_out}" PARENT_SCOPE)
endfunction()

set(EMBEDDED_FONT_SOURCES "")
foreach(_pair
    "3rdparty/MicroTeX/res/lm-math/latinmodern-math.otf:lm_math_otf"
    "3rdparty/MicroTeX/res/lm-math/latinmodern-math.clm1:lm_math_clm"
    "3rdparty/MicroTeX/res/firamath/FiraMath-Regular.otf:fira_math_otf"
    "3rdparty/MicroTeX/res/firamath/FiraMath-Regular.clm1:fira_math_clm"
    "3rdparty/MicroTeX/res/tex-gyre/texgyredejavu-math.otf:dejavu_math_otf"
    "3rdparty/MicroTeX/res/tex-gyre/texgyredejavu-math.clm1:dejavu_math_clm"
    "3rdparty/MicroTeX/res/ibmplexmath/IBMPlexMath-Regular.otf:ibmplex_math_otf"
    "3rdparty/MicroTeX/res/ibmplexmath/IBMPlexMath-Regular.clm1:ibmplex_math_clm"
    "3rdparty/MicroTeX/res/stixtwomath/STIX2Math.otf:stixtwo_math_otf"
    "3rdparty/MicroTeX/res/stixtwomath/STIX2Math.clm1:stixtwo_math_clm"
    "3rdparty/MicroTeX/res/libertinusmath/LibertinusMath-Regular.otf:libertinus_math_otf"
    "3rdparty/MicroTeX/res/libertinusmath/LibertinusMath-Regular.clm1:libertinus_math_clm"
    "3rdparty/MicroTeX/res/texgyrepagellamath/texgyrepagella-math.otf:pagella_math_otf"
    "3rdparty/MicroTeX/res/texgyrepagellamath/texgyrepagella-math.clm1:pagella_math_clm"
    "3rdparty/MicroTeX/res/eulermath/Euler-Math.otf:euler_math_otf"
    "3rdparty/MicroTeX/res/eulermath/Euler-Math.clm1:euler_math_clm"
)
    string(REPLACE ":" ";" _pair_list "${_pair}")
    list(GET _pair_list 0 _src)
    list(GET _pair_list 1 _sym)
    embed_binary_resource("${CMAKE_CURRENT_SOURCE_DIR}/${_src}" "${_sym}" _generated_cpp)
    list(APPEND EMBEDDED_FONT_SOURCES "${_generated_cpp}")
endforeach()

# vl-convert (see 3rdparty/vl-convert/README.md): ~84MB, far past where
# embed_binary_resource()'s CMake-string hex encoding above stays fast
# (confirmed live: didn't finish inside 60s at this size, vs. under a
# second for the font/gnuplot binaries that helper was built for). `ld -r
# -b binary` embeds the raw bytes directly as an object file instead, in
# under 100ms at any size, with no text intermediate -- linked straight
# into markdownview_core as a plain object file, with a tiny generated
# wrapper .cpp re-exporting ld's mangled _binary_..._start/_end symbols
# under the stable names chart_render_vegalite.cpp expects.
set(VLCONVERT_EMBED_SOURCES "")
if(ENABLE_VLCONVERT)
    set(_vlc_src "${CMAKE_CURRENT_SOURCE_DIR}/3rdparty/vl-convert/vl_convert_linux_x86_64")
    set(_vlc_obj "${CMAKE_CURRENT_BINARY_DIR}/embedded/vl_convert_linux_x86_64.o")
    add_custom_command(
        OUTPUT "${_vlc_obj}"
        COMMAND ${CMAKE_LINKER} -r -b binary -o "${_vlc_obj}" "vl_convert_linux_x86_64"
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/3rdparty/vl-convert"
        DEPENDS "${_vlc_src}"
        COMMENT "Embedding vl-convert binary (ld -r -b binary)"
        VERBATIM
    )
    set(_vlc_wrapper "${CMAKE_CURRENT_BINARY_DIR}/embedded/vl_convert_syms.cpp")
    file(WRITE "${_vlc_wrapper}" "\
#include <cstddef>\n\
extern \"C\" {\n\
extern const unsigned char _binary_vl_convert_linux_x86_64_start[];\n\
extern const unsigned char _binary_vl_convert_linux_x86_64_end[];\n\
}\n\
extern const unsigned char *const vl_convert_binary = _binary_vl_convert_linux_x86_64_start;\n\
extern const size_t vl_convert_binary_size = (size_t)(_binary_vl_convert_linux_x86_64_end - _binary_vl_convert_linux_x86_64_start);\n\
")
    set_source_files_properties("${_vlc_obj}" PROPERTIES GENERATED TRUE EXTERNAL_OBJECT TRUE)
    list(APPEND VLCONVERT_EMBED_SOURCES "${_vlc_obj}" "${_vlc_wrapper}")
endif()

# md4c: a plain-C, toolkit-agnostic CommonMark/GFM parser (replaces md4qt,
# which forced Qt6::Core on both plugin targets via its QString-typed AST
# and turned out to need Qt 6.5+ APIs this project doesn't otherwise
# require). md4c-html is its official HTML-renderer companion, used as-is
# for everything except fenced ```mermaid/plantuml code blocks and
# $...$/$$...$$ LaTeX math spans (rendered via md_html()'s
# MD_FLAG_LATEXMATHSPANS as <x-equation> tags) -- both are post-processed
# out of the resulting HTML in markdown_engine.cpp. See
# https://github.com/mity/md4c.
FetchContent_Declare(md4c
    GIT_REPOSITORY https://github.com/mity/md4c.git
    GIT_TAG        release-0.5.2
    GIT_SHALLOW    TRUE
)
set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
set(BUILD_MD2HTML_EXECUTABLE OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(md4c)

set(tinyxml2_SHARED_LIBS OFF CACHE BOOL "" FORCE)
set(tinyxml2_BUILD_TESTING OFF CACHE BOOL "" FORCE)
add_subdirectory(3rdparty/tinyxml2)

# MicroTeX ("microtex" target below): vendored from upstream's "openmath"
# branch, NOT master -- see the comment on renderMathTag() in
# markdown_engine.cpp for the full story of why. Both toolkit backends
# (microtex-qt, microtex-cairo) are built here so markdownview_core can
# stay toolkit-neutral while each plugin target links only the backend it
# actually needs. HAVE_LOG OFF: the default dumps MicroTeX's entire font/
# symbol tables (thousands of lines) to stdout on every single render --
# fine for its own sample apps, not for a plugin embedded in a file
# manager. BUILD_STATIC: keeps every plugin a single self-contained .wlx
# file, matching every other plugin's "copy the .wlx" install convention
# (platform/cairo's CMakeLists.txt needed a small patch for this -- see
# its own comment).
set(HAVE_LOG OFF CACHE BOOL "" FORCE)
set(BUILD_STATIC ON CACHE BOOL "" FORCE)
set(CAIRO ON CACHE BOOL "" FORCE)
set(QT ON CACHE BOOL "" FORCE)
add_subdirectory(3rdparty/MicroTeX)

# Core Markdown Rendering Library (Static Library) -- toolkit-neutral:
# md4c (parsing), librsvg+Cairo (SVG rasterization for Mermaid/PlantUML and
# downscaling of rendered figures -- see chart_render_vegalite.cpp), a curl
# subprocess (fetching those web renders), MicroTeX's core (LaTeX layout,
# backend-agnostic) -- no Qt, no GTK. Each plugin target supplies its own
# renderLatexToPng() implementation (see src/qt6/, src/gtk3/) and links it
# alongside this.
add_library(markdownview_core STATIC
    src/core/markdown_engine.cpp
    src/core/diagram_render.cpp
    # Always compiled, unlike the renderer below: the Kroki path needs the
    # same spec treatment before POSTing that vl-convert gets before
    # rendering, so the two editions lay a figure out identically.
    src/core/vegalite_spec.cpp
    $<IF:$<BOOL:${ENABLE_VLCONVERT}>,${CMAKE_CURRENT_SOURCE_DIR}/src/core/chart_render_vegalite.cpp,${CMAKE_CURRENT_SOURCE_DIR}/src/core/chart_render_vegalite_stub.cpp>
    $<IF:$<BOOL:${ENABLE_LOCAL_DIAGRAMS}>,${CMAKE_CURRENT_SOURCE_DIR}/src/core/diagram_render_local.cpp,${CMAKE_CURRENT_SOURCE_DIR}/src/core/diagram_render_local_stub.cpp>
    src/core/embedded_fonts.cpp
    ${EMBEDDED_FONT_SOURCES}
    ${VLCONVERT_EMBED_SOURCES}
)

target_include_directories(markdownview_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/src/core
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}/../../sdk
    ${CAIRO_INCLUDE_DIRS}
    ${RSVG_INCLUDE_DIRS}
    # Explicit rather than relying on md4c-html's PUBLIC usage requirement
    # propagating through target_link_libraries -- observed to not always
    # take effect (environment/CMake-version sensitive), so pinned directly.
    ${md4c_SOURCE_DIR}/src
)

target_link_libraries(markdownview_core PUBLIC
    md4c-html
    microtex
    ${CAIRO_LIBRARIES}
    ${RSVG_LIBRARIES}
)

# The vendored Rust archives, plus what the Graphviz objects bundled inside
# plantuml-little's archive resolve against: `z` (gvdevice.c's crc32) and
# `expat` (htmllex.c's XML parser, built in for HTML label geometry). Both
# are already pulled into the process by librsvg/GTK, so this adds no new
# runtime dependency -- the linker just needs them named. `stdc++` because
# Graphviz's C API wrapper is linked with g++.
#
# PUBLIC, and listed AFTER markdownview_core's own sources: static archives
# are order-sensitive, and the plugin targets link this list transitively.
if(ENABLE_LOCAL_DIAGRAMS)
    set(_supramark_lib "${CMAKE_CURRENT_SOURCE_DIR}/3rdparty/supramark/libmarkdownview_diagrams.a")
    if(NOT EXISTS "${_supramark_lib}")
        message(FATAL_ERROR
            "ENABLE_LOCAL_DIAGRAMS is ON but ${_supramark_lib} is missing. "
            "See 3rdparty/supramark/README.md for how to build it.")
    endif()
    # ONE archive covering both renderers. supramark's own per-renderer
    # `staticlib`s cannot both be linked into a single binary -- each bundles
    # its own Rust std, so the link fails on duplicate `rust_eh_personality`,
    # `std::panicking::EMPTY_PANIC` and friends. The vendored archive is
    # built from the small wrapper crate in 3rdparty/supramark/, which
    # depends on both and therefore links std once.
    target_link_libraries(markdownview_core PUBLIC
        "${_supramark_lib}"
        z
        expat
        stdc++
    )
endif()
target_link_directories(markdownview_core PUBLIC ${CAIRO_LIBRARY_DIRS} ${RSVG_LIBRARY_DIRS})
target_compile_options(markdownview_core PUBLIC ${CAIRO_CFLAGS_OTHER} ${RSVG_CFLAGS_OTHER})

# ---------------------------------------------------------------------
# Qt6 Lister Plugin Target
# ---------------------------------------------------------------------
if(ENABLE_QT6)
    find_package(Qt6 6.2 COMPONENTS Core Gui Widgets PrintSupport)
    if(Qt6_FOUND)
        add_library(markdownview_qt6 MODULE
            src/qt6/plugin_qt6.cpp
            src/qt6/latex_render_qt.cpp
        )
        set_target_properties(markdownview_qt6 PROPERTIES AUTOMOC ON)

        target_link_libraries(markdownview_qt6 PRIVATE
            markdownview_core
            microtex-qt
            Qt6::Core
            Qt6::Gui
            Qt6::Widgets
            Qt6::PrintSupport
        )

        # Statically link standard C++ runtime to prevent GLIBCXX version
        # mismatches across environments.
        #
        # Export ONLY the WLX "List*" C ABI (see wlx_exports.map). Without
        # this the plugin's vendored md4c symbols are exported at default
        # visibility and get interposed by the system libmd4c.so.0 that
        # Qt6Gui itself pulls in -- an ABI mismatch that segfaults DC on
        # some documents. The version script keeps every intra-module
        # reference bound to the vendored copy.
        target_link_options(markdownview_qt6 PRIVATE
            -static-libstdc++
            -static-libgcc
            "-Wl,--version-script=${CMAKE_CURRENT_SOURCE_DIR}/wlx_exports.map"
        )

        set_target_properties(markdownview_qt6 PROPERTIES
            PREFIX ""
            OUTPUT_NAME "markdownview_qt6"
            SUFFIX ".wlx"
        )
    else()
        message(WARNING "markdownview: Qt6 not found, skipping Qt6 build")
    endif()
endif()

# ---------------------------------------------------------------------
# GTK3 Lister Plugin Target
# ---------------------------------------------------------------------
if(ENABLE_GTK3)
    pkg_check_modules(GTK3 gtk+-3.0 webkit2gtk-4.1)
    pkg_check_modules(CairoMM cairomm-1.0)
    pkg_check_modules(PangoMM pangomm-1.4)
    pkg_check_modules(Freetype2 freetype2)
    find_package(Fontconfig)
    if(GTK3_FOUND AND CairoMM_FOUND AND PangoMM_FOUND AND Fontconfig_FOUND AND Freetype2_FOUND)
        add_library(markdownview_gtk3 MODULE
            src/gtk3/plugin_gtk3.cpp
            src/gtk3/latex_render_cairo.cpp
        )
        target_compile_definitions(markdownview_gtk3 PRIVATE BUILD_GTK_TARGET)
        target_include_directories(markdownview_gtk3 PRIVATE
            ${GTK3_INCLUDE_DIRS}
            ${CairoMM_INCLUDE_DIRS}
            ${PangoMM_INCLUDE_DIRS}
            ${Freetype2_INCLUDE_DIRS}
        )
        target_link_directories(markdownview_gtk3 PRIVATE
            ${GTK3_LIBRARY_DIRS} ${CairoMM_LIBRARY_DIRS} ${PangoMM_LIBRARY_DIRS} ${Freetype2_LIBRARY_DIRS}
        )
        target_compile_options(markdownview_gtk3 PRIVATE
            ${GTK3_CFLAGS_OTHER} ${CairoMM_CFLAGS_OTHER} ${PangoMM_CFLAGS_OTHER} ${Freetype2_CFLAGS_OTHER}
        )
        target_link_libraries(markdownview_gtk3 PRIVATE
            markdownview_core
            microtex-cairo
            ${GTK3_LIBRARIES}
            ${CairoMM_LIBRARIES}
            ${PangoMM_LIBRARIES}
            ${Freetype2_LIBRARIES}
            Fontconfig::Fontconfig
        )
        # Export ONLY the WLX "List*" C ABI (see wlx_exports.map), same as
        # the qt6 target -- keeps the vendored md4c (and everything else)
        # from being exported and interposed by a system md4c in the host
        # process. No -static-libstdc++ here, so this only localizes the
        # plugin's own symbols; the shared libstdc++.so is untouched.
        target_link_options(markdownview_gtk3 PRIVATE
            "-Wl,--version-script=${CMAKE_CURRENT_SOURCE_DIR}/wlx_exports.map"
        )
        # Deliberately NOT -static-libstdc++/-static-libgcc (unlike the qt6
        # target above). Confirmed via a live gdb session: statically linking
        # libstdc++ gives this .wlx its own private copy of C++ locale/
        # iostream facet templates, separate from the single libstdc++.so
        # every other component in DC's process shares. When two independent
        # copies of that machinery register facet IDs against the same
        # process-wide registry, a subsequent facet lookup can resolve to the
        # WRONG facet's vtable -- reproduced as a char-based
        # regex_traits<char> call landing inside an unrelated
        # codecvt<char16_t,...>::do_unshift, crashing on DC's own main
        # thread. structview, which never statically links libstdc++, never
        # showed this symptom. Sharing the dynamic libstdc++.so (the default;
        # no special flag needed) removes the mechanism outright.
        set_target_properties(markdownview_gtk3 PROPERTIES
            PREFIX ""
            OUTPUT_NAME "markdownview_gtk3"
            SUFFIX ".wlx"
        )
    else()
        message(WARNING "markdownview: GTK3/cairomm-1.0/pangomm-1.4 not found, skipping GTK3 build")
    endif()
endif()

# --- Symbol-export isolation (see sdk/exports/wlx.map) -------------------------
# Export ONLY the WLX "List*" C ABI from each .wlx; keep every internal,
# vendored, and C++-runtime symbol local so none can be interposed against
# Double Commander's own in-process Qt/GTK toolkit stack. if(TARGET) guards each
# so a variant disabled in this configuration is simply skipped.
foreach(_wlx_tgt markdownview_qt6 markdownview_gtk3)
    if(TARGET ${_wlx_tgt})
        target_link_options(${_wlx_tgt} PRIVATE
            "-Wl,--version-script=${CMAKE_CURRENT_SOURCE_DIR}/../../sdk/exports/wlx.map")
    endif()
endforeach()
