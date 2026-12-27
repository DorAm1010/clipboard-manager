cmake_minimum_required(VERSION 3.16)
project(ClipboardManager VERSION 0.1.0 LANGUAGES CXX)

# Objective-C++ is only needed on macOS (for clipboard_mac.mm). Enabling it
# unconditionally breaks the Linux build, where GCC ships no Objective-C++
# frontend (cc1objplus). Enable it only where it is actually used.
if(APPLE)
    enable_language(OBJCXX)

    # OFF by default so the everyday dev build (and every existing test/
    # install workflow that expects a flat ./build/clipboard-manager binary)
    # is completely unaffected. Turning this ON changes the SAME target's
    # output into a real double-clickable ClipboardManager.app bundle,
    # intended only for building a distributable release — see the
    # `BUILD_MACOS_APP_BUNDLE`-guarded blocks below.
    option(BUILD_MACOS_APP_BUNDLE "Package clipboard-manager as a macOS .app bundle for distribution, instead of a flat CLI binary" OFF)
endif()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# ─── Core library (everything except main()) ─────────────────────────────────
# Factored into a static library so both the application and the test
# executables link the same compiled objects (compile once, reuse).
set(CORE_SOURCES
    src/ClipboardManager.cpp
    src/ImageData.cpp
    src/PopupModel.cpp
    src/HistorySelection.cpp
    src/IpcProtocol.cpp
    src/CliTable.cpp
    src/HistoryCommands.cpp
    src/platform/hotkey_spec.cpp
    src/platform/paths.cpp
)

if(APPLE)
    list(APPEND CORE_SOURCES src/platform/clipboard_mac.mm src/platform/service_unix.cpp src/platform/hotkey_mac.mm src/platform/window_mac.mm)
elseif(WIN32)
    list(APPEND CORE_SOURCES src/platform/clipboard_win.cpp src/platform/service_win.cpp src/platform/hotkey_win.cpp src/platform/window_win.cpp)
elseif(UNIX)
    list(APPEND CORE_SOURCES src/platform/clipboard_linux.cpp src/platform/service_unix.cpp src/platform/hotkey_linux.cpp src/platform/window_linux.cpp)
endif()

add_library(clipboard_core STATIC ${CORE_SOURCES})

# PUBLIC so anything linking the core (app + tests) inherits the include paths.
target_include_directories(clipboard_core PUBLIC src src/platform)

# Platform link dependencies — PUBLIC so consumers inherit them too.
if(APPLE)
    # Carbon: RegisterEventHotKey for the global popup hotkey (hotkey_mac.mm).
    # See that file's header comment for why Carbon over the NSEvent global
    # monitor (no Accessibility permission prompt needed).
    # ApplicationServices: AXIsProcessTrustedWithOptions (Accessibility
    # permission check/prompt) and CGEventPost (synthesized paste keystroke),
    # both used by window_mac.mm's auto-paste-on-select.
    target_link_libraries(clipboard_core PUBLIC
        "-framework Cocoa"
        "-framework AppKit"
        "-framework Carbon"
        "-framework ApplicationServices"
    )
elseif(WIN32)
    # user32: clipboard APIs, RegisterHotKey (hotkey_win.cpp), and window/
    # control creation + SendInput for the synthesized paste keystroke
    # (window_win.cpp) — all native Win32, no extra dependency needed here,
    # unlike Linux's GTK3 requirement (see that branch's comment for why).
    # ws2_32: Winsock, used by service_win.cpp for the local IPC socket.
    # ws2_32 must be declared here rather than relying on the MSVC-only
    # `#pragma comment(lib, "Ws2_32.lib")` in service_win.cpp, which other
    # toolchains (MinGW/GCC, Clang) silently ignore.
    # windowscodecs + ole32: WIC (Windows Imaging Component) and COM, used by
    # clipboard_win.cpp to convert clipboard bitmaps (CF_DIB) to and from PNG.
    target_link_libraries(clipboard_core PUBLIC user32 ws2_32 windowscodecs ole32)

    # UNICODE/_UNICODE make system constants like IDC_ARROW resolve to their
    # wide-string (W) form consistently with the explicit *W-suffixed API
    # calls used throughout (CreateWindowExW, RegisterClassExW, etc.) —
    # without this, MAKEINTRESOURCE-based constants default to their ANSI
    # (char*) form and fail to compile against the *W functions.
    #
    # NOMINMAX prevents windows.h from defining max/min as preprocessor
    # macros, which would otherwise mangle every std::max/std::min call in
    # window_win.cpp into invalid syntax (MSVC error C2589) since the
    # macro expansion happens before the compiler ever sees std::max as a
    # qualified function name.
    target_compile_definitions(clipboard_core PUBLIC UNICODE _UNICODE NOMINMAX)
elseif(UNIX)
    # Requires libx11-dev, libxfixes-dev, libxtst-dev, libgtk-3-dev, and
    # pkg-config on Debian/Ubuntu.
    #
    # X11/Xfixes: clipboard polling (clipboard_linux.cpp) and the global
    # hotkey grab (hotkey_linux.cpp).
    # Xtst: XTestFakeKeyEvent, the synthesized paste keystroke used by
    # window_linux.cpp's auto-paste-on-select (the X11 analogue of macOS's
    # CGEventPost — see that file's header comment for why no permission
    # gate is needed here, unlike macOS's Accessibility prompt).
    # GTK3: the popup window itself (window_linux.cpp) — see that file's
    # header comment for why a toolkit is used here rather than raw Xlib
    # widgets, unlike the "native per-OS" approach on macOS/Windows.
    find_package(X11 REQUIRED)
    find_library(XTST_LIBRARY Xtst REQUIRED)
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(GTK3 REQUIRED gtk+-3.0)

    target_link_libraries(clipboard_core PUBLIC X11::X11 X11::Xfixes ${XTST_LIBRARY} ${GTK3_LIBRARIES})
    target_include_directories(clipboard_core PUBLIC ${GTK3_INCLUDE_DIRS})
    target_compile_options(clipboard_core PUBLIC ${GTK3_CFLAGS_OTHER})
endif()

# ─── Compiler warnings (shared by all targets) ───────────────────────────────
if(MSVC)
    set(PROJECT_WARNINGS /W4)
else()
    set(PROJECT_WARNINGS -Wall -Wextra -Wpedantic)
endif()
target_compile_options(clipboard_core PRIVATE ${PROJECT_WARNINGS})

# ─── CLI11 (command-line parsing) ────────────────────────────────────────────
include(FetchContent)
FetchContent_Declare(
    cli11
    GIT_REPOSITORY https://github.com/CLIUtils/CLI11.git
    GIT_TAG        v2.4.2
)
FetchContent_MakeAvailable(cli11)

# ─── Application ─────────────────────────────────────────────────────────────
add_executable(clipboard-manager src/main.cpp)
target_link_libraries(clipboard-manager PRIVATE clipboard_core CLI11::CLI11)
target_compile_options(clipboard-manager PRIVATE ${PROJECT_WARNINGS})

if(APPLE AND BUILD_MACOS_APP_BUNDLE)
    # Turns this same target's build output into ClipboardManager.app instead
    # of a flat binary. LSUIElement in the Info.plist (see
    # packaging/macos/Info.plist.in) hides it from the Dock/Cmd-Tab, matching
    # the NSApplicationActivationPolicyAccessory policy hotkey_mac.mm already
    # sets in code — this covers the same intent at the bundle-metadata level.
    set_target_properties(clipboard-manager PROPERTIES
        MACOSX_BUNDLE TRUE
        MACOSX_BUNDLE_INFO_PLIST "${CMAKE_SOURCE_DIR}/packaging/macos/Info.plist.in"
        MACOSX_BUNDLE_BUNDLE_NAME "Clipboard Manager"
        MACOSX_BUNDLE_GUI_IDENTIFIER "com.doramrani.ClipboardManager"
        MACOSX_BUNDLE_BUNDLE_VERSION "${PROJECT_VERSION}"
        MACOSX_BUNDLE_SHORT_VERSION_STRING "${PROJECT_VERSION}"
        # Renames only this build output to "Clipboard Manager.app" (Finder/
        # Applications-friendly) — does NOT rename the `clipboard-manager`
        # CMake target itself, so the plain-binary build's lowercase, hyphenated
        # CLI command name is completely unaffected.
        OUTPUT_NAME "Clipboard Manager"
    )
endif()

# ─── Install target ──────────────────────────────────────────────────────────
# `cmake --install build` copies the compiled binary to the system PATH so the
# user can run `clipboard-manager` from any directory in their terminal.
#
# The default install prefix is:
#   /usr/local          on macOS and Linux  → binary lands in /usr/local/bin
#   C:/Program Files    on Windows          → binary lands in …/bin
#
# Override the prefix at configure time:
#   cmake -S . -B build -DCMAKE_INSTALL_PREFIX=/your/path
#
# When BUILD_MACOS_APP_BUNDLE is ON, BUNDLE DESTINATION installs the whole
# ClipboardManager.app directory instead (there is no flat binary to place
# in bin/ in that configuration).
if(APPLE AND BUILD_MACOS_APP_BUNDLE)
    install(TARGETS clipboard-manager BUNDLE DESTINATION .)
else()
    install(TARGETS clipboard-manager
            RUNTIME DESTINATION bin)   # RUNTIME = executables (.exe on Windows)
endif()

# ─── Distribution packaging (macOS .dmg) ─────────────────────────────────────
# `cpack` (after building with -DBUILD_MACOS_APP_BUNDLE=ON) produces a .dmg
# with the .app and a symlink to /Applications — the standard "drag to
# install" experience — using CPack's built-in DragNDrop generator (no extra
# tooling, no cost).
if(APPLE AND BUILD_MACOS_APP_BUNDLE)
    set(CPACK_GENERATOR "DragNDrop")
    set(CPACK_PACKAGE_NAME "ClipboardManager")
    set(CPACK_PACKAGE_VERSION "${PROJECT_VERSION}")
    set(CPACK_DMG_VOLUME_NAME "Clipboard Manager ${PROJECT_VERSION}")
    include(CPack)
endif()

# ─── Tests ───────────────────────────────────────────────────────────────────
# enable_testing() registers the suite with CTest; `ctest` (or the CI step)
# then runs every add_test() target. The race regression test relies on its
# per-test TIMEOUT: if the start/stop race ever returns, a join() hangs and
# CTest fails the test instead of letting it block forever.
enable_testing()

add_executable(race_regression_test tests/race_regression_test.cpp)
target_link_libraries(race_regression_test PRIVATE clipboard_core)
target_compile_options(race_regression_test PRIVATE ${PROJECT_WARNINGS})

add_test(NAME race_regression COMMAND race_regression_test)
# Generous cap: the test completes in seconds when healthy; if it hangs (the
# bug regressed) CTest kills it here and reports failure.
set_tests_properties(race_regression PROPERTIES TIMEOUT 120)

add_executable(paste_entry_by_content_test tests/paste_entry_by_content_test.cpp)
target_link_libraries(paste_entry_by_content_test PRIVATE clipboard_core)
target_compile_options(paste_entry_by_content_test PRIVATE ${PROJECT_WARNINGS})

add_test(NAME paste_entry_by_content COMMAND paste_entry_by_content_test)
set_tests_properties(paste_entry_by_content PROPERTIES TIMEOUT 30)

# PopupModel holds the popup's pagination/search behaviour, which is shared by
# all three window backends. Testing it here covers that logic on every
# platform without needing a GUI.
add_executable(popup_model_test tests/popup_model_test.cpp)
target_link_libraries(popup_model_test PRIVATE clipboard_core)
target_compile_options(popup_model_test PRIVATE ${PROJECT_WARNINGS})

add_test(NAME popup_model COMMAND popup_model_test)
set_tests_properties(popup_model PROPERTIES TIMEOUT 30)

# The hotkey spec parser defines what a config file means on every platform,
# so its syntax and key names are pinned down by tests rather than rediscovered
# per OS.
add_executable(hotkey_spec_test tests/hotkey_spec_test.cpp)
target_link_libraries(hotkey_spec_test PRIVATE clipboard_core)
target_compile_options(hotkey_spec_test PRIVATE ${PROJECT_WARNINGS})

add_test(NAME hotkey_spec COMMAND hotkey_spec_test)
set_tests_properties(hotkey_spec PROPERTIES TIMEOUT 30)

# Image entries: dedup, pasting an older image, persistence as base64, size
# limits. Runs against an in-memory clipboard, so it needs no GUI and never
# touches the real clipboard.
add_executable(image_entry_test tests/image_entry_test.cpp)
target_link_libraries(image_entry_test PRIVATE clipboard_core)
target_compile_options(image_entry_test PRIVATE ${PROJECT_WARNINGS})

add_test(NAME image_entry COMMAND image_entry_test)
set_tests_properties(image_entry PROPERTIES TIMEOUT 60)

# Deleting history entries: the selection grammar shared by --clear, the
# interactive `c` command and the daemon, plus versioned all-or-nothing
# removal and the snapshot wire format.
add_executable(history_selection_test tests/history_selection_test.cpp)
target_link_libraries(history_selection_test PRIVATE clipboard_core)
target_compile_options(history_selection_test PRIVATE ${PROJECT_WARNINGS})

add_test(NAME history_selection COMMAND history_selection_test)
set_tests_properties(history_selection PROPERTIES TIMEOUT 30)

# The history commands (--history, --clear, --clear-matching) driven end to
# end through an in-process store, and the daemon's side of the protocol.
add_executable(history_commands_test tests/history_commands_test.cpp)
target_link_libraries(history_commands_test PRIVATE clipboard_core)
target_compile_options(history_commands_test PRIVATE ${PROJECT_WARNINGS})

add_test(NAME history_commands COMMAND history_commands_test)
set_tests_properties(history_commands PROPERTIES TIMEOUT 30)
