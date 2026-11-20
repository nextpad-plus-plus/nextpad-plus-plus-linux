#
# Nextpad++ Linux port — GTK4 + Scintilla (GTK4 backend) + Lexilla
#
# Migrated from the GTK3 port. Scintilla is the vendored GTK4 backend
# (bugaevc/scintilla, gtk4 branch) under scintilla/; Lexilla is unchanged
# (toolkit-agnostic). See docs/00_EXECUTIVE_SUMMARY.md and the M-phase plan.
#
cmake_minimum_required(VERSION 3.20)
project(NextpadPlusPlusLinux C CXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING
        "Default build type (Debug|Release|RelWithDebInfo|MinSizeRel)" FORCE)
    message(STATUS "No build type specified — defaulting to Release.")
endif()

find_package(PkgConfig REQUIRED)
pkg_check_modules(GTK4 REQUIRED gtk4)
pkg_check_modules(UCHARDET REQUIRED uchardet)   # GAP-57 CJK detection
# GAP-171 Paste with Hyperlinks (offline HTML parse). Packaging builds set
# NPP_LIBXML2_STATIC_PREFIX (tools/build-libxml2-static.sh) to link a
# minimal --without-icu libxml2 STATICALLY: Ubuntu 26 removed the libxml2
# package/soname (2.14 break), and the distro's own libxml2.a would drag in
# version-churning ICU sonames. Dev builds keep the system dylib.
if(NPP_LIBXML2_STATIC_PREFIX)
    set(LIBXML2_INCLUDE_DIRS "${NPP_LIBXML2_STATIC_PREFIX}/include/libxml2")
    set(LIBXML2_LIBRARIES "${NPP_LIBXML2_STATIC_PREFIX}/lib/libxml2.a" m)
    set(LIBXML2_LIBRARY_DIRS "")
else()
    pkg_check_modules(LIBXML2 REQUIRED libxml-2.0)
endif()

set(SCI_ROOT "${CMAKE_SOURCE_DIR}/scintilla")
set(LEX_ROOT "${CMAKE_SOURCE_DIR}/lexilla")
set(SRC      "${CMAKE_SOURCE_DIR}/src")
set(RES      "${CMAKE_SOURCE_DIR}/resources")

# GAP-112 — About dialog facts, read from the vendored trees at configure
# time so they cannot drift from what is actually built.
function(_npp_dotted OUTVAR FILE FALLBACK)
  set(_v "${FALLBACK}")
  if(EXISTS "${FILE}")
    file(READ "${FILE}" _raw)
    string(STRIP "${_raw}" _raw)
    if(_raw MATCHES "^([0-9])([0-9])([0-9])$")
      set(_v "${CMAKE_MATCH_1}.${CMAKE_MATCH_2}.${CMAKE_MATCH_3}")
    elseif(_raw)
      set(_v "${_raw}")
    endif()
  endif()
  set(${OUTVAR} "${_v}" PARENT_SCOPE)
endfunction()
_npp_dotted(NPP_SCI_VERSION "${CMAKE_SOURCE_DIR}/scintilla/version.txt" "unknown")
_npp_dotted(NPP_LEX_VERSION "${CMAKE_SOURCE_DIR}/lexilla/version.txt" "unknown")
file(GLOB _npp_sci_patches "${CMAKE_SOURCE_DIR}/scintilla-patches/*.patch")
list(LENGTH _npp_sci_patches NPP_SCI_PATCHES)
message(STATUS "Scintilla ${NPP_SCI_VERSION} (+${NPP_SCI_PATCHES} patches), Lexilla ${NPP_LEX_VERSION}")

# -----------------------------------------------------------------------------
# Scintilla — GTK4 backend.
#
# The GTK4 port ships its own makefile under scintilla/gtk4/ which also drives
# the GObject enum/marshaller codegen. Rather than re-implement that codegen in
# CMake, we invoke the makefile and link the resulting shared library.
# -----------------------------------------------------------------------------
set(SCI_GTK4 "${SCI_ROOT}/gtk4")
set(SCI_SO   "${SCI_ROOT}/bin/libscintilla.so")

# Scintilla patch 0005 (scintilla-patches/) compiles the repo-level regex/
# backends (NppRegexSearch std::regex default + opt-in BoostRegexSearch,
# shared verbatim with the macOS port) INTO libscintilla.so via
# SCI_OWNREGEX — the backends use Scintilla-internal symbols that
# -fvisibility=hidden keeps private to that library. The app only sees
# regex/NppRegexSearch.h (flag constants) and the exported
# gNppUseBoostRegex toggle that prefs.c flips.
add_custom_command(
    OUTPUT  "${SCI_SO}"
    COMMAND make shared
    WORKING_DIRECTORY "${SCI_GTK4}"
    COMMENT "Building GTK4 Scintilla backend (bugaevc/scintilla, SCI_OWNREGEX)"
    VERBATIM)
add_custom_target(scintilla_build DEPENDS "${SCI_SO}")

# -----------------------------------------------------------------------------
# Lexilla — platform-agnostic syntax-highlighting library (unchanged from GTK3).
# -----------------------------------------------------------------------------
file(GLOB LEX_SRCS
    "${LEX_ROOT}/src/*.cxx"
    "${LEX_ROOT}/lexers/*.cxx"
    "${LEX_ROOT}/lexlib/*.cxx"
)
# Lexilla's vendored LexUser.cxx pulls in <windows.h>; swap in our cross-platform
# variant (windows.h removed, _itoa → sprintf) so clones build standalone.
list(FILTER LEX_SRCS EXCLUDE REGEX "LexUser\\.cxx$")
list(APPEND LEX_SRCS "${CMAKE_SOURCE_DIR}/vendor/LexUser.cxx")

add_library(lexilla STATIC ${LEX_SRCS})
target_include_directories(lexilla PUBLIC
    "${LEX_ROOT}/include" "${LEX_ROOT}/src" "${LEX_ROOT}/lexlib" "${LEX_ROOT}/access"
    "${SCI_ROOT}/include" "${SCI_ROOT}/src"
)
target_compile_definitions(lexilla PUBLIC SCI_LEXER)
# GCC 14 no longer pulls intptr_t in via <stddef.h>; Sci_Position.h needs it.
target_compile_options(lexilla PRIVATE "-include" "cstdint")

# LexSearchResult.cxx uses a Notepad++ Scintilla.h patch (SearchResultMarkings)
# absent from the stock vendored Scintilla — force-include the vendored shim.
set_source_files_properties("${LEX_ROOT}/lexers/LexSearchResult.cxx" PROPERTIES
    COMPILE_OPTIONS "-include;${CMAKE_SOURCE_DIR}/vendor/SearchResultMarkings.h")

# -----------------------------------------------------------------------------
# Application — nextpad-plus-plus
# -----------------------------------------------------------------------------
set(APP_SRCS
    # Glue
    "${SRC}/main.c"
    "${SRC}/instance_router.c"
    "${SRC}/lexilla_bridge.cpp"
    "${SRC}/fuzzy_bridge.cpp"
    "${CMAKE_SOURCE_DIR}/fuzzy/FuzzyMatcher.cxx"
    "${CMAKE_SOURCE_DIR}/fuzzy/FuzzyText.cxx"
    "${SRC}/recent.c"
    "${SRC}/fileassoc.c"
    "${SRC}/updatecheck.c"
    "${SRC}/updatecard.c"
    "${SRC}/stubs.c"
    "${SRC}/paths.c"
    # GTK4 migration helpers
    "${SRC}/npp_menu.c"
    # Editor core (G3.1)
    "${SRC}/editor.c"
    "${SRC}/encoding.c"
    "${SRC}/i18n.c"
    # G2 — themes + lexers
    "${SRC}/stylestore.c"
    "${SRC}/lexer.c"
    "${SRC}/udl.c"
    "${SRC}/udl_editor.c"
    "${SRC}/find_window.c"
    # Dark / Light / Auto appearance manager
    "${SRC}/theme.c"
    # G3 — file features
    "${SRC}/session.c"
    "${SRC}/backup.c"
    "${SRC}/doclist.c"
    # G4 — toolbar
    "${SRC}/toolbar.c"
    # G5 — find / replace
    "${SRC}/findreplace.c"
    "${SRC}/findinfiles.c"
    # G6 — autocomplete
    "${SRC}/autocomplete.c"
    "${SRC}/acapi.c"
    "${SRC}/udladmin.c"
    # G7 — status bar, git gutter, change history, macro, spell
    "${SRC}/statusbar.c"
    "${SRC}/gitgutter.c"
    "${SRC}/changehistory.c"
    "${SRC}/macro.c"
    "${SRC}/macrobatch.c"
    "${SRC}/spell.c"
    # G8 — side panels
    "${SRC}/docmap.c"
    "${SRC}/funclist.c"
    "${SRC}/funclist_xml.c"
    "${SRC}/workspace.c"
    "${SRC}/searchresults.c"
    "${SRC}/charpanel.c"
    "${SRC}/cliphistory.c"
    # G9 — preferences, shortcut mapper, style editor, misc dialogs
    "${SRC}/prefs.c"
    "${SRC}/shortcutmap.c"
    "${SRC}/styleeditor.c"
    "${SRC}/columneditor.c"
    "${SRC}/run.c"
    "${SRC}/project.c"
    # G10 — plugin system
    "${SRC}/plugin.c"
    "${SRC}/pluginsadmin.c"
    # G18 — full Git panel
    "${SRC}/gitpanel.c"
    # G21 — floating side panels
    "${SRC}/floating.c"
    "${SRC}/panelstate.c"
    # G34 — uniform side-panel chrome wrapper
    "${SRC}/panel_frame.c"
    # G29 — Markdown preview panel
    "${SRC}/mdpreview.c"
    # G14 — Split view
    "${SRC}/split.c"
    # P4 — langs.xml parser
    "${SRC}/langsmgr.c"
    # P5 — XML-driven context menus
    "${SRC}/ctxmenu.c"
    # P6 — toolbarButtonsConf.xml parser
    "${SRC}/toolbarconf.c"
    # GAP-171 — Paste Special ▸ Paste with Hyperlinks (HTML/RTF → [text](url))
    "${SRC}/pastelinks.c"
)

add_executable(nextpad_pp ${APP_SRCS})
set_target_properties(nextpad_pp PROPERTIES OUTPUT_NAME "Nextpad++")
add_dependencies(nextpad_pp scintilla_build)

target_include_directories(nextpad_pp PRIVATE
    "${SRC}"
    "${SCI_ROOT}/include" "${SCI_ROOT}/gtk4"
    "${LEX_ROOT}/include"
    "${CMAKE_SOURCE_DIR}/regex"
    "${CMAKE_SOURCE_DIR}/fuzzy"
    "${CMAKE_SOURCE_DIR}/fuzzy/rapidfuzz"
    ${GTK4_INCLUDE_DIRS} ${LIBXML2_INCLUDE_DIRS}
)
# RESOURCES_DIR is baked in at compile time. For a dev build it points at
# the in-tree resources/. For a packaged build, pass -DNPP_RES_DIR=<path>
# (e.g. /usr/share/nextpad-plus-plus) so the installed binary finds the
# resources copied there by the install rules below.
if(NOT DEFINED NPP_RES_DIR)
    set(NPP_RES_DIR "${RES}")
endif()
target_compile_definitions(nextpad_pp PRIVATE
    GTK
    RESOURCES_DIR="${NPP_RES_DIR}"
    NPP_SCI_VERSION="${NPP_SCI_VERSION}"
    NPP_LEX_VERSION="${NPP_LEX_VERSION}"
    NPP_SCI_PATCHES=${NPP_SCI_PATCHES}
)
target_compile_options(nextpad_pp PRIVATE ${GTK4_CFLAGS_OTHER})
set_source_files_properties("${SRC}/lexilla_bridge.cpp" PROPERTIES
    COMPILE_OPTIONS "-include;cstdint")

# libscintilla.so lives next to the build tree; embed an rpath so the binary
# finds it without an install step.
#
# INSTALL_RPATH is a DIFFERENT path on purpose. libscintilla.so is a private
# bundled library, and installing it into CMAKE_INSTALL_LIBDIR put it in
# Debian's multiarch dir (lib/x86_64-linux-gnu) because that is what
# GNUInstallDirs picks on the BUILD host — a directory Fedora's linker never
# searches, so the .rpm installed fine and then failed with
# "libscintilla.so: cannot open shared object file" (caught 2026-08-02 by a
# real dnf install in a Fedora 43 container). It now goes to a private
# directory found via a RELOCATABLE $ORIGIN rpath, which resolves identically
# on every distro and under any CMAKE_INSTALL_PREFIX. This also stops the
# developer's absolute build path from being baked into shipped binaries.
set_target_properties(nextpad_pp PROPERTIES
    BUILD_RPATH   "${SCI_ROOT}/bin"
    INSTALL_RPATH "$ORIGIN/../lib/nextpad-plus-plus")

find_package(X11)   # Window menu: Move to Monitor (X11 sessions only)
target_link_libraries(nextpad_pp PRIVATE
    "${SCI_SO}"
    lexilla
    ${GTK4_LIBRARIES} ${UCHARDET_LIBRARIES} ${LIBXML2_LIBRARIES}
    ${X11_LIBRARIES}
    m
)
target_link_directories(nextpad_pp PRIVATE ${GTK4_LIBRARY_DIRS} ${UCHARDET_LIBRARY_DIRS} ${LIBXML2_LIBRARY_DIRS})

# -----------------------------------------------------------------------------
# Install / packaging targets
# -----------------------------------------------------------------------------
include(GNUInstallDirs)

install(TARGETS nextpad_pp RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
# GAP-109 — the man page (nextpad-plus-plus.1) and the in-app Command
# Line Arguments help both document `nextpad-plus-plus`, but nothing
# installed it, so the documented command did not exist. Ship it as a
# symlink beside the real binary.
install(CODE "
  file(MAKE_DIRECTORY \"\$ENV{DESTDIR}${CMAKE_INSTALL_FULL_BINDIR}\")
  execute_process(COMMAND \"${CMAKE_COMMAND}\" -E create_symlink
                  \"Nextpad++\"
                  \"\$ENV{DESTDIR}${CMAKE_INSTALL_FULL_BINDIR}/nextpad-plus-plus\")
")
# Private libdir (NOT CMAKE_INSTALL_LIBDIR — see the INSTALL_RPATH note
# above): a plain "lib/nextpad-plus-plus" is valid on both Debian- and
# RPM-family layouts, and the $ORIGIN rpath points straight at it.
install(FILES "${SCI_SO}" DESTINATION lib/nextpad-plus-plus)
# Install the contents of resources/ directly under .../nextpad-plus-plus
# so the tree matches RESOURCES_DIR (= NPP_RES_DIR) baked into the binary.
# GAP-137 — ALLOW-list, not a deny-list. The shipped payload is exactly
# three file types (.png icons, .xml configs/themes/parsers, the single
# udl-ac-index.json), so matching those three keeps every future stray
# out of the package by construction; a deny-list would need updating
# every time something new lands in the tree, which is how the 1.1.0
# packages ended up carrying ~3 MB of dead weight. The EXCLUDEs below
# cover what an allow-list cannot: directories (FILES_MATCHING filters
# files only) and macOS artwork that happens to be .png.
install(DIRECTORY resources/ DESTINATION ${CMAKE_INSTALL_DATADIR}/nextpad-plus-plus
        # FILES_MATCHING must precede every PATTERN (CMake requirement).
        FILES_MATCHING
        PATTERN "*.png"
        PATTERN "*.svg"     # panel-chrome *-symbolic.svg (panel_frame.c, 2026-08-11)
        PATTERN "*.xml"
        PATTERN "*.json"
        PATTERN ".git" EXCLUDE
        # The hicolor tree is installed separately under share/icons/hicolor
        # for the system icon theme; don't duplicate it here.
        PATTERN "icons/hicolor" EXCLUDE
        PATTERN "en.lproj" EXCLUDE          # macOS bundle strings
        PATTERN "tmp" EXCLUDE               # scratch dirs never ship
        PATTERN "dmg-background*" EXCLUDE)  # macOS installer artwork (.png)

install(FILES packaging/nextpad-plus-plus.desktop
        DESTINATION ${CMAKE_INSTALL_DATADIR}/applications
        RENAME org.nextpad.NextpadPP.desktop)
install(FILES packaging/org.nextpad.NextpadPP.metainfo.xml
        DESTINATION ${CMAKE_INSTALL_DATADIR}/metainfo)
install(FILES packaging/nextpad-plus-plus.1
        DESTINATION ${CMAKE_INSTALL_MANDIR}/man1)

# AppArmor userns grant (Ubuntu 24.04+) — required for WebKitGTK-based
# plugins to run their sandbox. Absolute path on purpose: AppArmor only
# reads /etc/apparmor.d, regardless of CMAKE_INSTALL_PREFIX. DESTDIR
# staging (deb builds) prefixes it as usual. Loading is the package
# postinst's job (tools/make-deb.sh); a plain `cmake --install` needs a
# manual `apparmor_parser -r /etc/apparmor.d/nextpad-plus-plus`.
install(FILES packaging/apparmor/nextpad-plus-plus
        DESTINATION /etc/apparmor.d)

# Application icon — the freedesktop hicolor tree under
# resources/icons/hicolor/<size>/apps/nextpad-plus-plus.png is shipped as
# the system icon theme entry. The .desktop file references the bare
# name 'nextpad-plus-plus'; the dock / app picker resolves it through
# hicolor at the right size.
install(DIRECTORY resources/icons/hicolor/
        DESTINATION ${CMAKE_INSTALL_DATADIR}/icons/hicolor
        FILES_MATCHING PATTERN "nextpad-plus-plus.*")

# -----------------------------------------------------------------------------
# Terminal editor (`npp`) — opt-in. Off by default so this configure produces
# exactly the GUI's targets; ON builds tui/ (scintilla_curses, the ported
# chrome, the headless npp_core through src/sci_backend.h's CURSES seam) and
# registers the first ctest entries. See tui/CMakeLists.txt and docs/12 §8.
# -----------------------------------------------------------------------------
option(NPP_BUILD_TUI "Build the terminal editor (npp)" OFF)
if(NPP_BUILD_TUI)
    pkg_check_modules(NCURSESW REQUIRED ncursesw)   # Debian: adds -ltinfo
    # Packaging builds (make-deb/make-rpm) set NPP_STATIC_NCURSES: npp then
    # carries ncurses inside instead of trusting the host's flavor. The
    # distros VERSION their ncurses symbols differently — Debian NCURSESW6_*,
    # openSUSE NCURSES6_TINFO_* only (GH #8: hard loader error on Tumbleweed),
    # Fedora none (cosmetic loader warnings) — so a foreign-built dynamic npp
    # can never be right everywhere. Ubuntu's libncursesw.a is dependency-
    # clean (no ICU-style baggage; +~370 KB raw, ~120 KB compressed) and
    # terminfo is still read from the host at runtime, same binary format
    # everywhere. Dev builds stay dynamic.
    if(NPP_STATIC_NCURSES)
        find_library(NCURSESW_A NAMES libncursesw.a REQUIRED)
        find_library(TINFO_A    NAMES libtinfo.a    REQUIRED)
        set(NCURSESW_LIBRARIES ${NCURSESW_A} ${TINFO_A})
    endif()
    enable_testing()
    add_subdirectory(tui)

    # npplnx-8pu.10 — IdProbe: a real plugin .so driven through the GUI
    # app under Xvfb; asserts the live host ID layout, the allocator
    # semantics and the Change History menu behavior. Expectations live
    # in tests/idprobe/check.sh and move WITH src/npp_scintilla_ids.h.
    add_library(IdProbe MODULE tests/idprobe/IdProbe.c)
    set_target_properties(IdProbe PROPERTIES PREFIX "" OUTPUT_NAME "IdProbe")
    target_include_directories(IdProbe PRIVATE src scintilla/include
                               scintilla/gtk4 ${GTK4_INCLUDE_DIRS})
    target_link_libraries(IdProbe PRIVATE "${SCI_SO}" ${GTK4_LIBRARIES})
    target_link_directories(IdProbe PRIVATE ${GTK4_LIBRARY_DIRS})
    set_target_properties(IdProbe PROPERTIES
                          BUILD_RPATH "${SCI_ROOT}/bin")
    foreach(_scen solo ch fleet font)
        add_test(NAME app.idprobe.${_scen}
                 COMMAND ${CMAKE_SOURCE_DIR}/tests/idprobe/check.sh ${_scen}
                         $<TARGET_FILE:nextpad_pp> $<TARGET_FILE:IdProbe>)
        set_tests_properties(app.idprobe.${_scen} PROPERTIES
                             SKIP_RETURN_CODE 77 TIMEOUT 180)
    endforeach()
    install(FILES packaging/npp.1
            DESTINATION ${CMAKE_INSTALL_MANDIR}/man1)
endif()
