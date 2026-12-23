cmake_minimum_required(VERSION 3.20)
project(molink-core LANGUAGES CXX)

# The Win7 x86 MinGW kit carries GCC 8.1, whose newest standard is gnu++2a
# with an incomplete library. The code only needs C++17 there; pass
# -DMOLINK_CXX_STANDARD=17 for that build.
set(MOLINK_CXX_STANDARD 20 CACHE STRING
  "C++ standard for molink-core (17 for Win7 x86 / GCC 8)")
set(CMAKE_CXX_STANDARD ${MOLINK_CXX_STANDARD})
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_OBJCXX_STANDARD 20)
set(CMAKE_OBJCXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# libuvcpp has to have been built with the WebSocket modules on. If you are
# building it from source, configure it with:
#
#   cmake -S libuvcpp -B build-libuvcpp \
#     -DUVCPP_BUILD_WEB=ON \
#     -DUVCPP_BUILD_WEBAPP=ON \
#     -DCMAKE_INSTALL_PREFIX=/path/to/prefix
#
set(UVP_REQUESTED_FEATURES websocket)

option(MOLINK_OPTION_WEBTRANSPORT
  "Build the WebTransport session transport (needs libuvcpp with WebTransport)" ON)

option(MOLINK_BUILD_CORE
  "Build the molink-core executable (requires libuvcpp with WEB and WEBAPP)" ON)

# The host-only product (被控端专用, moLink Host) ships the same core source but
# must refuse outbound sessions from the start, without relying on the shell,
# the installer order or a pre-existing settings file. Configuring the build
# that provides the host-only package's molink-core.exe with this ON flips the
# compiled default in settings.h (default_host_only()) to true.
#
# It is deliberately a default, not a lock: the user may still turn host_only
# off in settings, and the settings file wins after the host-only core has
# written it. The full product's build never passes this option, so its core
# keeps host_only=false. The settings test is compiled in the same build and
# asserts the resulting default.
option(MOLINK_HOST_ONLY_BUILD
  "Default host_only to true (被控端专用 core build)" OFF)
if(MOLINK_HOST_ONLY_BUILD)
  # Directory scope so molink-core and every test target that compiles
  # settings.cpp see the same default.
  add_compile_definitions(MOLINK_HOST_ONLY_BUILD=1)
  message(STATUS "molink: host-only build; host_only defaults to true")
endif()

# libuvcpp is found two ways, because it ships two ways and neither covers the
# other:
#
#   - `cmake --install` writes a package config (lib/cmake/uvcpp), so
#     `find_package(uvcpp)` works and yields the namespaced target
#     `uvcpp::uvcpp`.
#   - The prebuilt release archives ship pkg-config and *no* CMake config file,
#     so for those the only way in is `uvcpp.pc`.
#
# Point UVCPP_ROOT or CMAKE_PREFIX_PATH at an unpacked release if it is not
# installed in a standard prefix.
set(MOLINK_UVCPP_PREFIX "" CACHE PATH
  "Unpacked libuvcpp release archive (include/ and lib/, bin/ on Windows)")

# The UDP relay transport calls libuv directly. Linux links the system libuv;
# a Windows release archive that statically links libuv does not expose it, so
# that one transport is omitted instead of failing the whole build.
set(MOLINK_HAVE_UDP_RELAY 1)

# WebRTC (Phase 4): an H.264 video track and a data channel per session, with
# signaling over the existing session socket. Off by default: it needs
# libdatachannel, which is not part of any of the release kits yet.
option(MOLINK_ENABLE_WEBRTC
  "Build the WebRTC video track and data channel (needs libdatachannel)" OFF)

if(MOLINK_BUILD_CORE)
  if(MOLINK_UVCPP_PREFIX)
    # CI uses the release archive directly instead of building libuvcpp from
    # source. It ships no CMake package config, so create an imported target.
    if(NOT EXISTS "${MOLINK_UVCPP_PREFIX}/include/uvcpp/uvcpp_config.h")
      message(FATAL_ERROR
        "MOLINK_UVCPP_PREFIX does not look like a libuvcpp release archive: "
        "${MOLINK_UVCPP_PREFIX}")
    endif()
    add_library(uvcpp_prebuilt SHARED IMPORTED)
    set_target_properties(uvcpp_prebuilt PROPERTIES
      INTERFACE_INCLUDE_DIRECTORIES "${MOLINK_UVCPP_PREFIX}/include")
    if(WIN32)
      find_library(_uvp_implib NAMES uvcpp libuvcpp
        PATHS "${MOLINK_UVCPP_PREFIX}/lib" NO_DEFAULT_PATH NO_CMAKE_FIND_ROOT_PATH)
      find_file(_uvp_dll NAMES uvcpp.dll libuvcpp.dll
        PATHS "${MOLINK_UVCPP_PREFIX}/bin" NO_DEFAULT_PATH NO_CMAKE_FIND_ROOT_PATH)
      if(NOT _uvp_implib OR NOT _uvp_dll)
        message(FATAL_ERROR
          "libuvcpp release archive is missing uvcpp.lib or uvcpp.dll")
      endif()
      set_target_properties(uvcpp_prebuilt PROPERTIES
        IMPORTED_IMPLIB "${_uvp_implib}"
        IMPORTED_LOCATION "${_uvp_dll}")
      find_library(_uvp_uv NAMES uv libuv
        PATHS "${MOLINK_UVCPP_PREFIX}/lib" NO_DEFAULT_PATH NO_CMAKE_FIND_ROOT_PATH)
      if(_uvp_uv)
        set_target_properties(uvcpp_prebuilt PROPERTIES
          INTERFACE_LINK_LIBRARIES "${_uvp_uv}")
      else()
        # The 1.8.6 MSVC archive statically links libuv and ships no uv.lib.
        # Keep the core linkable; the relay ladder falls back to QUIC/TCP/H2/WS.
        set(MOLINK_HAVE_UDP_RELAY 0)
        message(STATUS
          "molink: libuvcpp archive has no uv.lib; UDP relay transport omitted")
      endif()
    else()
      find_file(_uvp_so NAMES libuvcpp.so libuvcpp.dylib
        PATHS "${MOLINK_UVCPP_PREFIX}/lib" NO_DEFAULT_PATH NO_CMAKE_FIND_ROOT_PATH)
      if(NOT _uvp_so)
        message(FATAL_ERROR
          "libuvcpp release archive is missing lib/libuvcpp.so")
      endif()
      set_target_properties(uvcpp_prebuilt PROPERTIES
        IMPORTED_LOCATION "${_uvp_so}")
      # The UDP relay transport calls libuv directly. Linux links the system
      # libuv; if it is absent, omit that transport instead of failing to link.
      find_library(_uvp_uv NAMES uv libuv)
      if(_uvp_uv)
        set_target_properties(uvcpp_prebuilt PROPERTIES
          INTERFACE_LINK_LIBRARIES "${_uvp_uv}")
      else()
        set(MOLINK_HAVE_UDP_RELAY 0)
        message(STATUS
          "molink: system libuv not found; UDP relay transport omitted")
      endif()
    endif()
    set(UVP_UVCPP_TARGET uvcpp_prebuilt)
    set(UVP_UVCPP_PREFIX "${MOLINK_UVCPP_PREFIX}")
    set(UVP_UVCPP_LIBDIR "$<TARGET_FILE_DIR:uvcpp_prebuilt>")
    set(UVP_UVCPP_ROUTE "prebuilt archive (${MOLINK_UVCPP_PREFIX})")
  else()
  find_package(uvcpp 1.7.0 CONFIG QUIET)

  if(uvcpp_FOUND)
    set(UVP_UVCPP_TARGET uvcpp::uvcpp)
    set(UVP_UVCPP_LIBDIR "$<TARGET_FILE_DIR:uvcpp::uvcpp>")
    set(UVP_UVCPP_ROUTE "CMake package (${uvcpp_DIR})")

    # The installed uvcpp package advertises <prefix>/include/libuv even when
    # libuv was not installed there. CMake treats a missing imported include
    # directory as a hard error at generate time, so drop those entries and add
    # the prefix include/lib paths that actually exist.
    get_target_property(_uvp_include_dirs uvcpp::uvcpp INTERFACE_INCLUDE_DIRECTORIES)
    if(_uvp_include_dirs)
      set(_uvp_clean_includes "")
      foreach(_dir ${_uvp_include_dirs})
        if(EXISTS "${_dir}")
          list(APPEND _uvp_clean_includes "${_dir}")
        endif()
      endforeach()
      # uvcpp_DIR is <prefix>/lib/cmake/uvcpp
      get_filename_component(_uvp_prefix "${uvcpp_DIR}/../../.." ABSOLUTE)
      if(EXISTS "${_uvp_prefix}/include")
        list(APPEND _uvp_clean_includes "${_uvp_prefix}/include")
      endif()
      set_target_properties(uvcpp::uvcpp PROPERTIES
        INTERFACE_INCLUDE_DIRECTORIES "${_uvp_clean_includes}")
      set(UVP_UVCPP_PREFIX "${_uvp_prefix}")
    endif()
  else()
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(UVCPP REQUIRED IMPORTED_TARGET "uvcpp>=1.7.0")
    set(UVP_UVCPP_TARGET PkgConfig::UVCPP)
    set(UVP_UVCPP_PREFIX "${UVCPP_PREFIX}")
    # A release archive's uvcpp.pc may not list libuv in Requires, but the
    # UDP relay transport calls uv_* directly, so link it explicitly.
    pkg_check_modules(UVLIB QUIET IMPORTED_TARGET libuv)
    if(UVLIB_FOUND)
      set(UVP_LIBUV_TARGET PkgConfig::UVLIB)
    else()
      find_library(_uvp_uv NAMES uv libuv)
      if(_uvp_uv)
        set(UVP_LIBUV_TARGET "${_uvp_uv}")
      endif()
    endif()
    # PkgConfig::UVCPP is an interface target, so $<TARGET_FILE_DIR:...> is
    # invalid for it; the -L directory is what the tests' RPATH needs.
    if(UVCPP_LIBDIR)
      set(UVP_UVCPP_LIBDIR "${UVCPP_LIBDIR}")
    elseif(UVCPP_LIBRARY_DIRS)
      list(GET UVCPP_LIBRARY_DIRS 0 UVP_UVCPP_LIBDIR)
    else()
      set(UVP_UVCPP_LIBDIR "${UVCPP_PREFIX}/lib")
    endif()
    set(UVP_UVCPP_ROUTE "pkg-config (${UVCPP_VERSION})")
  endif()
  endif()

  message(STATUS "uvp: libuvcpp via ${UVP_UVCPP_ROUTE}")
endif()

if(MOLINK_BUILD_CORE)
  # ICE/P2P uses the external-socket mode added in Antruly/libjuice. Point
  # MOLINK_LIBJUICE_DIR at a local checkout for offline builds; otherwise CI
  # fetches the pinned fork commit.
  set(MOLINK_LIBJUICE_DIR "" CACHE PATH
    "Patched libjuice source tree (external socket mode)")
  if(MOLINK_LIBJUICE_DIR)
    add_subdirectory("${MOLINK_LIBJUICE_DIR}" "${CMAKE_BINARY_DIR}/libjuice"
                     EXCLUDE_FROM_ALL)
  else()
    include(FetchContent)
    set(NO_TESTS ON CACHE BOOL "" FORCE)
    FetchContent_Declare(libjuice
      GIT_REPOSITORY https://github.com/Antruly/libjuice.git
      GIT_TAG ea7fdce765311634103193bfcc5370916d2c0230)
    FetchContent_MakeAvailable(libjuice)
  endif()
  set(MOLINK_LIBJUICE_TARGET LibJuice::LibJuiceStatic)
endif()

set(MOLINK_CORE_SOURCES
  src/main.cpp
  src/crash_dump.cpp
  src/platform/crash_dump_windows.cpp
  src/platform/crash_dump_posix.cpp
  src/shutdown_flag.cpp
  src/api.cpp
  src/chat_hub.cpp
  src/directory_listing.cpp
  src/file_transfer.cpp
  src/port_forward.cpp
  src/portmap_api.cpp
  src/call_hub.cpp
  src/server_client.cpp
  src/net/device_address.cpp
  src/net/endpoint.cpp
  src/net/directory_keepalive.cpp
  src/server_status_json.cpp
  src/audio/audio.cpp
  src/audio/windows_audio.cpp
  src/audio/opus_encoder_posix.cpp
  src/audio/opus_encoder_win32.cpp
  src/audio/pulse_audio.cpp
  src/audio/windows_voice.cpp
  src/capture/capture.cpp
  src/capture/cursor_pixels.cpp
  src/capture/quality_profile.cpp
  src/capture/synthetic_capture.cpp
  src/capture/x11_capture.cpp
  src/capture/wayland_capture.cpp
  src/wayland/portal.cpp
  src/capture/windows_capture.cpp
  src/capture/windows_gdi_capture.cpp
  src/capture/windows_secure_capture.cpp
  src/capture/capture_switch.cpp
  src/capture/frame_encode.cpp
  src/capture/pipeline_stats.cpp
  src/stats/host_stats.cpp
  src/stats/drop_rate.cpp
  src/stats/stream_rate.cpp
  src/notify/telegram_rules.cpp
  src/notify/session_events.cpp
  src/notify/telegram.cpp
  src/notify/telegram_store.cpp
  src/capture/dirty_rects.cpp
  src/capture/av1_encoder.cpp
  src/capture/vpx_stream_encoder.cpp
  src/capture/av1_frame.cpp
  src/surface/frame_surface.cpp
  src/surface/surface_compositor.cpp
  src/clipboard/x11_clipboard.cpp
  src/clipboard/windows_clipboard.cpp
  src/clipboard/windows_data_object.cpp
  src/clipboard/windows_virtual_clipboard.cpp
  src/clipboard/virtual_file_stream.cpp
  src/clipboard/clipboard_files.cpp
  src/clipboard/clipboard_image.cpp
  src/clipboard/clipboard_image_win.cpp
  src/clipboard/clipboard_route.cpp
  src/clipboard/cf_html.cpp
  src/clipboard/x11_clipboard_fuse.cpp
  src/clipboard_stage.cpp
  src/clipboard_lazy.cpp
  src/clipboard_pull.cpp
  src/clipboard_virtual.cpp
  src/input/wayland_input.cpp
  src/access_requests.cpp
  src/auth_state.cpp
  src/compression.cpp
  src/diag_log.cpp
  src/discovery.cpp
  src/download_root.cpp
  src/settings.cpp
  src/totp.cpp
  src/ui_store.cpp
  src/platform/platform_input.cpp
  src/platform/platform_clipboard.cpp
  src/platform/platform_audio.cpp
  src/platform/platform_capture.cpp
  src/platform/platform_executable.cpp
  src/platform/platform_host.cpp
  src/platform/shared_mapping.cpp
  src/platform/platform_display_awake.cpp
  src/platform/display_session.cpp
  src/platform/platform_process.cpp
  src/platform/process_memory.cpp
  src/platform/process_cpu.cpp
  src/platform/host_process.cpp
  src/platform/child_process.cpp
  src/platform/file_mode.cpp
  src/platform/file_descriptor.cpp
  src/platform/session_helper.cpp
  src/platform/secure_desktop_watch.cpp
  src/platform/console_exit_windows.cpp
  src/platform/console_exit_posix.cpp
  src/platform/file_info.cpp
  src/platform/x11_damage.cpp
  src/platform/net_addresses.cpp
  src/platform/host_address.cpp
  src/input/x11_input.cpp
  src/input/windows_input.cpp
  src/input/windows_secure_input.cpp
  src/input/macos_input.cpp
  src/input/input_event.cpp
  src/input/key_alias.cpp
  src/input/keymap.cpp
  src/input/text_encoding.cpp
  src/config.cpp
  src/identity.cpp
  src/update_logic.cpp
  src/platform/update_environment.cpp
  src/update_service.cpp
  src/update_http.cpp
  src/tls_identity.cpp
  src/lock_state.cpp
  src/net/ip_allowlist.cpp
  src/net/outbound_policy.cpp
  src/net/discovery_beacon.cpp
  src/net/discovery_channel.cpp
  src/net/directory_http.cpp
  src/net/id_register_diagnostics.cpp
  src/session_registry.cpp
  src/session_preset.cpp
  src/service_control.cpp
  src/platform/service_windows.cpp
  src/platform/service_linux.cpp
  src/platform/service_other.cpp
  src/test_pattern.cpp
  src/transport/ws_transport.cpp
  src/transport/video_send.cpp
  src/transport/tile_deflate.cpp
  src/transport/juice_transport.cpp
  src/transport/relay_transport.cpp
  src/transport/channel_scheduler.cpp
  src/transport/relay_stream_transport.cpp
  src/transport/quic_relay_transport.cpp
  src/transport/udp_relay_transport.cpp
  src/transport/h3_relay_transport.cpp
  src/transport/tls_pin.cpp
  src/transport/relay_ladder.cpp
  src/transport/switchable_transport.cpp
  src/transport/dataplane.cpp
  src/transport/connect_proxy.cpp
  src/transport/direct_proxy.cpp
  src/transport/port_forward_bridge.cpp
  src/transport/stream_transport.cpp
  src/transport/quic_listener.cpp
  src/transport/h3_ws_listener.cpp
  src/transport/h3_ws_transport.cpp
  src/transport/web_ws_transport.cpp
  src/transport/h2_ws_transport.cpp
  src/transport/h2_relay_transport.cpp
  src/transport/tcp_listener.cpp
  src/transport/peer_transports.cpp
  src/p2p/ice_agent.cpp
  src/p2p/p2p_manager.cpp
  src/util.cpp
  src/session_controller.cpp
  src/viewer_capabilities.cpp
  src/platform/pty_posix.cpp
  src/platform/pty_windows.cpp
  src/terminal/terminal_service.cpp
  src/terminal/terminal_ws.cpp
  src/protocol/frame_packet.cpp
)

# WebTransport (Phase 5) is compiled only when the libuvcpp in use provides it:
# a 1.9 build has the session type and draft-13 stream framing, 1.8 has neither.
set(MOLINK_HAVE_WEBTRANSPORT 0)
if(MOLINK_OPTION_WEBTRANSPORT AND UVP_UVCPP_PREFIX)
  set(_molink_wt_header
      "${UVP_UVCPP_PREFIX}/include/http3/uvcpp_h3_wt_session.h")
  set(_molink_ws_header
      "${UVP_UVCPP_PREFIX}/include/http3/uvcpp_h3_ws_connection.h")
  set(_molink_uvcpp_cfg
      "${UVP_UVCPP_PREFIX}/include/uvcpp/uvcpp_config.h")
  if(EXISTS "${_molink_wt_header}" AND EXISTS "${_molink_ws_header}" AND
     EXISTS "${_molink_uvcpp_cfg}")
    # The header alone is not enough: without HTTP/3 the class inside is
    # compiled out and using it would fail to link. Require the feature bit.
    file(STRINGS "${_molink_uvcpp_cfg}" _molink_uvcpp_http3
         REGEX "^#[ ]*define[ ]+UVCPP_HTTP3_ENABLE[ ]+1")
    if(_molink_uvcpp_http3)
      set(MOLINK_HAVE_WEBTRANSPORT 1)
      list(APPEND MOLINK_CORE_SOURCES
        src/transport/wt_transport.cpp
        src/transport/wt_framing.cpp)
    endif()
  endif()
endif()

if(APPLE)
  enable_language(OBJCXX)
  list(APPEND MOLINK_CORE_SOURCES
    src/capture/macos_capture.mm
    src/capture/macos_cursor.mm
    src/clipboard/macos_clipboard.mm)
endif()

# AV1 rectangle encoding is optional. SVT-AV1 encodes large changed
# rectangles; dav1d decodes them on the receiving core. Without either library
# the build keeps the tile path and the encoder interface reports itself
# unavailable.
#
# The development packages are enough; point MOLINK_AV1_SDK at an unpacked
# tree (usr/include + usr/lib/<triplet>) when they are not installed:
#
#   cmake -S backend -B backend/build -DMOLINK_ENABLE_AV1=ON \
#     -DMOLINK_AV1_SDK=/path/to/av1-sdk
option(MOLINK_ENABLE_AV1
  "Enable AV1 rectangle encoding (needs SVT-AV1, dav1d)" OFF)
set(MOLINK_AV1_SDK "" CACHE PATH
  "Unpacked AV1 dev tree (usr/include, usr/lib) when the packages are absent")
set(MOLINK_SVT_AV1_FOUND 0)
set(MOLINK_DAV1D_FOUND 0)
if(MOLINK_ENABLE_AV1)
  if(MOLINK_AV1_SDK)
    find_path(SVT_AV1_INCLUDE_DIR EbSvtAv1Enc.h
      HINTS "${MOLINK_AV1_SDK}/usr/include" PATH_SUFFIXES svt-av1)
    find_path(DAV1D_INCLUDE_DIR dav1d/dav1d.h
      HINTS "${MOLINK_AV1_SDK}/usr/include")
    find_library(SVT_AV1_LIBRARY NAMES SvtAv1Enc
      HINTS "${MOLINK_AV1_SDK}/usr/lib/x86_64-linux-gnu"
            "${MOLINK_AV1_SDK}/usr/lib")
    find_library(DAV1D_LIBRARY NAMES dav1d
      HINTS "${MOLINK_AV1_SDK}/usr/lib/x86_64-linux-gnu"
            "${MOLINK_AV1_SDK}/usr/lib")
  else()
    find_path(SVT_AV1_INCLUDE_DIR EbSvtAv1Enc.h PATH_SUFFIXES svt-av1)
    find_path(DAV1D_INCLUDE_DIR dav1d/dav1d.h)
    find_library(SVT_AV1_LIBRARY NAMES SvtAv1Enc)
    find_library(DAV1D_LIBRARY NAMES dav1d)
  endif()
  if(SVT_AV1_INCLUDE_DIR AND SVT_AV1_LIBRARY)
    set(MOLINK_SVT_AV1_FOUND 1)
  endif()
  if(DAV1D_INCLUDE_DIR AND DAV1D_LIBRARY)
    set(MOLINK_DAV1D_FOUND 1)
  endif()
  if(NOT MOLINK_SVT_AV1_FOUND)
    message(STATUS "molink: SVT-AV1 not found; AV1 encoding disabled")
  endif()
  if(NOT MOLINK_DAV1D_FOUND)
    message(STATUS "molink: dav1d not found; AV1 decoding disabled")
    if(MOLINK_REQUIRE_DAV1D)
      message(FATAL_ERROR
        "MOLINK_REQUIRE_DAV1D=ON but dav1d was not found (DAV1D_INCLUDE_DIR=${DAV1D_INCLUDE_DIR}, DAV1D_LIBRARY=${DAV1D_LIBRARY}).")
    endif()
  endif()
endif()
if(MOLINK_REQUIRE_DAV1D AND NOT MOLINK_ENABLE_AV1)
  message(FATAL_ERROR "MOLINK_REQUIRE_DAV1D=ON needs MOLINK_ENABLE_AV1=ON")
endif()

# VP9/VP8 stream encoding is optional: libvpx provides the encoder cells. The
# page decodes both through WebCodecs. Point MOLINK_VPX_SDK at an unpacked
# libvpx dev tree when the headers are not installed:
#
#   cmake -S backend -B backend/build -DMOLINK_ENABLE_VPX=ON \
#     -DMOLINK_VPX_SDK=/path/to/libvpx-dev-root
option(MOLINK_ENABLE_VPX
  "Enable VP9/VP8 stream encoding (needs libvpx)" OFF)
set(MOLINK_VPX_SDK "" CACHE PATH
  "Unpacked libvpx dev tree (usr/include, usr/lib) when the package is absent")
# A packaging build that is supposed to ship the stream path must fail loudly
# when the SDK was not found: the resulting core silently stays tiles-only,
# which is exactly the "native shows no picture" report from Windows 7.
option(MOLINK_REQUIRE_VPX
  "Fail the configure step when libvpx is not found" OFF)
option(MOLINK_REQUIRE_DAV1D
  "Fail the configure step when dav1d (AV1 decode) is not found" OFF)
set(MOLINK_HAVE_VPX 0)
if(MOLINK_ENABLE_VPX)
  if(MOLINK_VPX_SDK)
    find_path(VPX_INCLUDE_DIR vpx/vpx_encoder.h
      HINTS "${MOLINK_VPX_SDK}/usr/include")
    find_library(VPX_LIBRARY NAMES vpx
      HINTS "${MOLINK_VPX_SDK}/usr/lib/x86_64-linux-gnu"
            "${MOLINK_VPX_SDK}/usr/lib")
  else()
    find_path(VPX_INCLUDE_DIR vpx/vpx_encoder.h)
    find_library(VPX_LIBRARY NAMES vpx)
  endif()
  if(VPX_INCLUDE_DIR AND VPX_LIBRARY)
    set(MOLINK_HAVE_VPX 1)
    message(STATUS "molink: VP9/VP8 stream encoding enabled (libvpx ${VPX_LIBRARY})")
  elseif(MOLINK_REQUIRE_VPX)
    message(FATAL_ERROR
      "MOLINK_REQUIRE_VPX=ON but libvpx was not found (VPX_INCLUDE_DIR=${VPX_INCLUDE_DIR}, VPX_LIBRARY=${VPX_LIBRARY}). "
      "Point VPX_INCLUDE_DIR/VPX_LIBRARY at an unpacked libvpx tree.")
  else()
    message(STATUS "molink: libvpx not found; VP9/VP8 streams disabled")
  endif()
endif()
if(MOLINK_REQUIRE_VPX AND NOT MOLINK_ENABLE_VPX)
  message(FATAL_ERROR "MOLINK_REQUIRE_VPX=ON needs MOLINK_ENABLE_VPX=ON")
endif()


# NVIDIA NVENC AV1 rectangles. The header is vendored under third_party, so
# the feature is available on any build with the NVIDIA driver at runtime; the
# encoder is loaded with LoadLibrary/dlopen and no import library is needed.
option(MOLINK_ENABLE_NVENC "Enable NVIDIA NVENC AV1 rectangles" ON)
set(MOLINK_NVENC_SDK "" CACHE PATH
  "Optional ffnvcodec include tree (contains ffnvcodec/nvEncodeAPI.h)")
set(MOLINK_HAVE_NVENC 0)
if(MOLINK_ENABLE_NVENC)
  find_path(NVENC_INCLUDE_DIR ffnvcodec/nvEncodeAPI.h
    HINTS "${CMAKE_CURRENT_SOURCE_DIR}/third_party"
          "${MOLINK_NVENC_SDK}/include")
  if(NVENC_INCLUDE_DIR AND EXISTS
     "${NVENC_INCLUDE_DIR}/ffnvcodec/nvEncodeAPI.h")
    set(MOLINK_HAVE_NVENC 1)
    list(APPEND MOLINK_CORE_SOURCES
      src/capture/nvenc_av1_encoder.cpp
      src/platform/nvenc_api_win32.cpp
      src/platform/nvenc_api_posix.cpp)
  endif()
endif()

if(MOLINK_ENABLE_WEBRTC)
  find_package(LibDataChannel CONFIG QUIET)
  if(NOT LibDataChannel_FOUND)
    message(FATAL_ERROR
      "MOLINK_ENABLE_WEBRTC=ON but libdatachannel was not found; point "
      "CMAKE_PREFIX_PATH at its install tree")
  endif()
  # The H.264 video track needs libdatachannel's media half
  # (`rtc::H264RtpPacketizer` lives behind RTC_ENABLE_MEDIA). A media-less
  # build fails deep inside rtc_session.cpp with a wall of "is not a member of
  # rtc" errors, so say what is actually wrong here instead. vcpkg's port turns
  # media off unless its `srtp` feature is enabled (INVERTED_FEATURES srtp
  # NO_MEDIA), i.e. `libdatachannel[srtp]`.
  get_target_property(_molink_rtc_defs LibDataChannel::LibDataChannel
                      INTERFACE_COMPILE_DEFINITIONS)
  if(NOT _molink_rtc_defs OR
     NOT ("RTC_ENABLE_MEDIA=1" IN_LIST _molink_rtc_defs OR
          "RTC_ENABLE_MEDIA" IN_LIST _molink_rtc_defs))
    message(FATAL_ERROR
      "MOLINK_ENABLE_WEBRTC=ON but this libdatachannel was built without "
      "media support (no H.264 RTP packetizer). Rebuild it with media on; "
      "with vcpkg that means the `srtp` feature: libdatachannel[srtp].")
  endif()
  list(APPEND MOLINK_CORE_SOURCES src/webrtc/rtc_session.cpp)
  set(MOLINK_HAVE_WEBRTC 1)
  message(STATUS "molink: WebRTC video track + data channel enabled")
else()
  set(MOLINK_HAVE_WEBRTC 0)
endif()

if(MOLINK_BUILD_CORE)
  if(NOT MOLINK_HAVE_UDP_RELAY)
    list(REMOVE_ITEM MOLINK_CORE_SOURCES src/transport/udp_relay_transport.cpp)
  endif()
  add_executable(molink-core ${MOLINK_CORE_SOURCES})
  target_include_directories(molink-core PRIVATE src)

  # Windows: declare UTF-8 as the process ANSI code page. File names arrive as
  # UTF-8 and are converted explicitly at the std::filesystem boundary, but the
  # manifest also covers the C runtime and any narrow Win32 call left in the
  # clipboard/capture code. MSVC embeds the XML directly; MinGW compiles a
  # small resource script instead.
  if(WIN32)
    if(MSVC)
      target_link_options(molink-core PRIVATE
        "/MANIFEST:EMBED"
        "/MANIFESTINPUT:${CMAKE_CURRENT_SOURCE_DIR}/src/molink-core.manifest")
    else()
      target_sources(molink-core PRIVATE src/molink-core.rc)
      set_source_files_properties(src/molink-core.rc PROPERTIES
        COMPILE_FLAGS "-I\"${CMAKE_CURRENT_SOURCE_DIR}/src\"")
    endif()
  endif()

  # Per-device self-signed certificate generation for the encrypted
  # transports. The runtime OpenSSL used by libuvcpp is a separate copy; the
  # certificate is exchanged as PEM, so the two never share objects.
  # OpenSSL generates the per-device certificate. Builds without it (some
  # macOS runner images) keep the encryption settings but report the identity
  # as unavailable instead of failing the whole release.
  # HTTP/3 WebSocket sessions (RFC 9220) need the h3 WebSocket header that
  # libuvcpp releases started shipping in 1.8.4. Without it the listener still
  # builds but start() reports HTTP/3 as unavailable.
  set(MOLINK_HAVE_H3_WS 0)
  if(UVP_UVCPP_PREFIX AND EXISTS
     "${UVP_UVCPP_PREFIX}/include/http3/uvcpp_h3_ws_connection.h")
    set(MOLINK_HAVE_H3_WS 1)
  endif()
  # WebTransport SETTINGS advertisement. Browsers only send the
  # `:protocol = webtransport` extended CONNECT after they see this in our
  # SETTINGS (draft-ietf-webtrans-http3 §3.1), so without it the page's
  # `new WebTransport()` fails on `ready` with ERR_METHOD_NOT_SUPPORTED and the
  # host never sees a CONNECT at all. Older libuvcpp builds have neither the
  # field nor the setter: probe the header instead of assuming a version.
  set(MOLINK_HAVE_WT_SETTINGS 0)
  if(MOLINK_HAVE_WEBTRANSPORT AND UVP_UVCPP_PREFIX)
    file(STRINGS
         "${UVP_UVCPP_PREFIX}/include/http3/uvcpp_h3_connection.h"
         _molink_wt_settings
         REGEX "set_webtransport_max_sessions")
    if(_molink_wt_settings)
      set(MOLINK_HAVE_WT_SETTINGS 1)
    endif()
  endif()
  target_compile_definitions(molink-core PRIVATE
    MOLINK_HAVE_H3_WS=${MOLINK_HAVE_H3_WS}
    MOLINK_HAVE_WT_SETTINGS=${MOLINK_HAVE_WT_SETTINGS}
    MOLINK_HAVE_WEBTRANSPORT=${MOLINK_HAVE_WEBTRANSPORT})

  # WebRTC video track + data channel (Phase 4). The library brings its own
  # libjuice, so ICE behaviour matches the native P2P path.
  if(MOLINK_HAVE_WEBRTC)
    target_compile_definitions(molink-core PRIVATE MOLINK_HAVE_WEBRTC=1)
    target_link_libraries(molink-core PRIVATE LibDataChannel::LibDataChannel)
  else()
    target_compile_definitions(molink-core PRIVATE MOLINK_HAVE_WEBRTC=0)
  endif()

  # HTTP/2 WebSocket (RFC 8441) needs both the h2 WS connection and the
  # webapp's transport-agnostic extended CONNECT session (libuvcpp 1.8.6).
  set(MOLINK_HAVE_H2_WS 0)
  if(UVP_UVCPP_PREFIX AND EXISTS
     "${UVP_UVCPP_PREFIX}/include/http2/uvcpp_h2_ws_connection.h"
     AND EXISTS "${UVP_UVCPP_PREFIX}/include/webapp/uvcpp_web_ws.h")
    set(MOLINK_HAVE_H2_WS 1)
  endif()
  target_compile_definitions(molink-core PRIVATE
    MOLINK_HAVE_H2_WS=${MOLINK_HAVE_H2_WS}
    MOLINK_HAVE_UDP_RELAY=${MOLINK_HAVE_UDP_RELAY})

  find_package(OpenSSL QUIET)
  if(OpenSSL_FOUND)
    target_link_libraries(molink-core PRIVATE OpenSSL::SSL OpenSSL::Crypto)
    target_compile_definitions(molink-core PRIVATE MOLINK_HAVE_OPENSSL=1)
    message(STATUS "molink: device certificate support enabled")
  else()
    target_compile_definitions(molink-core PRIVATE MOLINK_HAVE_OPENSSL=0)
    message(STATUS "molink: OpenSSL not found; encrypted transport disabled")
  endif()

  if(MOLINK_SVT_AV1_FOUND)
    target_compile_definitions(molink-core PRIVATE MOLINK_HAVE_SVT_AV1=1)
    target_include_directories(molink-core PRIVATE ${SVT_AV1_INCLUDE_DIR})
    target_link_libraries(molink-core PRIVATE ${SVT_AV1_LIBRARY})
    message(STATUS "molink: AV1 rectangle encoding enabled (SVT-AV1)")
  endif()
  if(MOLINK_DAV1D_FOUND)
    target_compile_definitions(molink-core PRIVATE MOLINK_HAVE_DAV1D=1)
    target_include_directories(molink-core PRIVATE ${DAV1D_INCLUDE_DIR})
    target_link_libraries(molink-core PRIVATE ${DAV1D_LIBRARY})
    message(STATUS "molink: AV1 rectangle decoding enabled (dav1d)")
  endif()
  if(MOLINK_HAVE_VPX)
    target_compile_definitions(molink-core PRIVATE MOLINK_HAVE_VPX=1)
    target_include_directories(molink-core PRIVATE ${VPX_INCLUDE_DIR})
    target_link_libraries(molink-core PRIVATE ${VPX_LIBRARY})
  endif()
  if(MOLINK_HAVE_NVENC)
    target_compile_definitions(molink-core PRIVATE MOLINK_HAVE_NVENC=1)
    target_include_directories(molink-core PRIVATE ${NVENC_INCLUDE_DIR})
    if(WIN32)
      target_link_libraries(molink-core PRIVATE d3d11 dxgi dxguid)
    else()
      target_link_libraries(molink-core PRIVATE ${CMAKE_DL_LIBS})
    endif()
    message(STATUS "molink: NVIDIA NVENC AV1 encoder enabled")
  endif()

  # Linux screen capture. X11/XShm is the first backend; a PipeWire portal
  # backend can be added behind the same capture_source interface.
  set(MOLINK_HAVE_X11 0)
  if(UNIX AND NOT APPLE)
    find_package(X11 QUIET)
    if(X11_FOUND AND TARGET X11::Xext)
      set(MOLINK_HAVE_X11 1)
    endif()
  endif()

  # Virtual clipboard files (viewer side): remote clipboard entries become a
  # read-only FUSE mount, so copying transfers nothing and pasting pulls ranges
  # on demand. Optional: without libfuse3 the core falls back to downloading.
  set(MOLINK_HAVE_FUSE 0)
  if(UNIX AND NOT APPLE)
    find_package(PkgConfig QUIET)
    if(PkgConfig_FOUND)
      pkg_check_modules(FUSE3 QUIET fuse3)
      if(FUSE3_FOUND)
        set(MOLINK_HAVE_FUSE 1)
      endif()
    endif()
  endif()

  if(WIN32)
    # crypt32: a static libcrypto's CAPI engine calls the Windows certificate
    # store APIs directly (MinGW builds against a static OpenSSL need it).
    target_link_libraries(molink-core PRIVATE
      d3d11 dxgi dxguid gdi32 user32 ole32 uuid ws2_32 iphlpapi advapi32
      shell32 crypt32 windowscodecs
      # The Windows terminal bridge compares this process with the console
      # session user (WTSQuerySessionInformation) before deciding that a
      # direct ConPTY is safe.
      wtsapi32
      # MiniDumpWriteDump for the in-process crash dump.
      dbghelp
      # BCryptGenRandom, the kernel entropy source behind the 2FA secret.
      bcrypt)
    if(MINGW)
      # WASAPI format GUIDs (KSDATAFORMAT_SUBTYPE_*) live in ksguid on MinGW;
      # MSVC pulls them in through the SDK's default libraries.
      target_link_libraries(molink-core PRIVATE ksguid)
    endif()
  endif()
  if(MINGW AND CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND
     CMAKE_CXX_COMPILER_VERSION VERSION_LESS 9)
    # GCC 8 keeps std::filesystem in a separate runtime library.
    target_link_libraries(molink-core PRIVATE stdc++fs)
  endif()
  if(APPLE)
    # IOKit carries the power assertion that keeps the display awake while a
    # viewer is connected (platform/platform_display_awake.cpp).
    target_link_libraries(molink-core PRIVATE
      "-framework ApplicationServices" "-framework AppKit" "-framework Foundation"
      "-framework IOKit")
  endif()

  if(MOLINK_HAVE_X11)
    target_compile_definitions(molink-core PRIVATE MOLINK_HAVE_X11=1)
    target_link_libraries(molink-core PRIVATE X11::X11 X11::Xext)
    message(STATUS "molink: X11 screen capture enabled")
  else()
    target_compile_definitions(molink-core PRIVATE MOLINK_HAVE_X11=0)
    message(STATUS "molink: X11 screen capture unavailable; synthetic frames only")
  endif()

  # XDamage over a connection of its own (libxcb, platform/x11_damage.cpp).
  # 0.12.311 removed the damage subscription together with the libX11 event
  # loop that tripped issue #628; the subscription is what told the capture
  # thread that the screen was static, so without it every sampling slot reads
  # the whole screen. This puts the subscription back on a socket libX11 never
  # touches. Optional: when the headers are missing the loop keeps sampling.
  set(MOLINK_HAVE_XCB_DAMAGE 0)
  if(MOLINK_HAVE_X11)
    find_path(XCB_DAMAGE_INCLUDE_DIR xcb/damage.h)
    find_library(XCB_DAMAGE_LIBRARY xcb-damage)
    find_library(XCB_LIBRARY xcb)
    if(XCB_DAMAGE_INCLUDE_DIR AND XCB_DAMAGE_LIBRARY AND XCB_LIBRARY)
      set(MOLINK_HAVE_XCB_DAMAGE 1)
    endif()
  endif()
  if(MOLINK_HAVE_XCB_DAMAGE)
    target_compile_definitions(molink-core PRIVATE MOLINK_HAVE_XCB_DAMAGE=1)
    target_include_directories(molink-core PRIVATE ${XCB_DAMAGE_INCLUDE_DIR})
    target_link_libraries(molink-core PRIVATE ${XCB_DAMAGE_LIBRARY}
      ${XCB_LIBRARY})
    message(STATUS "molink: X11 damage subscription enabled (libxcb)")
  else()
    target_compile_definitions(molink-core PRIVATE MOLINK_HAVE_XCB_DAMAGE=0)
    message(STATUS "molink: X11 damage subscription off; the capture loop samples on its timer")
  endif()

  # Wayland capture and input go through xdg-desktop-portal: ScreenCast over
  # PipeWire for pixels, RemoteDesktop over D-Bus for input. Both dependencies
  # are optional so the portable build keeps working on X11-only systems.
  set(MOLINK_HAVE_WAYLAND 0)
  if(UNIX AND NOT APPLE)
    find_package(PkgConfig QUIET)
    if(PkgConfig_FOUND)
      pkg_check_modules(PIPEWIRE QUIET libpipewire-0.3)
      pkg_check_modules(PORTAL_DBUS1 QUIET dbus-1)
      if(PIPEWIRE_FOUND AND PORTAL_DBUS1_FOUND)
        set(MOLINK_HAVE_WAYLAND 1)
      endif()
    endif()
  endif()
  if(MOLINK_HAVE_WAYLAND)
    target_compile_definitions(molink-core PRIVATE MOLINK_HAVE_WAYLAND=1)
    target_include_directories(molink-core PRIVATE ${PIPEWIRE_INCLUDE_DIRS}
                                                   ${PORTAL_DBUS1_INCLUDE_DIRS})
    target_link_directories(molink-core PRIVATE ${PIPEWIRE_LIBRARY_DIRS}
                                                ${PORTAL_DBUS1_LIBRARY_DIRS})
    target_link_libraries(molink-core PRIVATE ${PIPEWIRE_LIBRARIES}
                                              ${PORTAL_DBUS1_LIBRARIES})
    message(STATUS "molink: Wayland portal capture/input enabled")
  else()
    target_compile_definitions(molink-core PRIVATE MOLINK_HAVE_WAYLAND=0)
    message(STATUS "molink: Wayland portal support unavailable")
  endif()

  if(MOLINK_HAVE_FUSE)
    target_compile_definitions(molink-core PRIVATE MOLINK_HAVE_FUSE=1)
    target_include_directories(molink-core PRIVATE ${FUSE3_INCLUDE_DIRS})
    target_link_directories(molink-core PRIVATE ${FUSE3_LIBRARY_DIRS})
    # Link the static archive when the distribution ships one. The SONAME of
    # the shared library is not stable across releases (3.14 exports
    # libfuse3.so.3, 3.16 libfuse3.so.4), so a package built on a newer runner
    # refuses to start on an older target with "libfuse3.so.4: cannot open
    # shared object file". The archive removes the dependency entirely.
    find_library(MOLINK_FUSE3_STATIC NAMES libfuse3.a fuse3
      PATHS ${FUSE3_LIBRARY_DIRS} NO_DEFAULT_PATH)
    if(MOLINK_FUSE3_STATIC AND MOLINK_FUSE3_STATIC MATCHES "\\.a$")
      target_link_libraries(molink-core PRIVATE ${MOLINK_FUSE3_STATIC})
      set(MOLINK_FUSE3_STATIC_LINKED TRUE)
      message(STATUS "molink: FUSE linked statically (${MOLINK_FUSE3_STATIC})")
    else()
      target_link_libraries(molink-core PRIVATE ${FUSE3_LIBRARIES})
      set(MOLINK_FUSE3_STATIC_LINKED FALSE)
      message(STATUS "molink: FUSE linked against libfuse3 at runtime")
    endif()
    message(STATUS "molink: FUSE virtual clipboard enabled")
  else()
    target_compile_definitions(molink-core PRIVATE MOLINK_HAVE_FUSE=0)
    message(STATUS "molink: libfuse3 not found; virtual clipboard unavailable")
  endif()

  # The manifest names the executable, and uvp resolves it as build/<name>.
  # Multi-configuration generators (Visual Studio, Xcode) would otherwise append a
  # per-configuration directory and put it in build/Debug/<name>, so the project
  # would build and then not be startable by the tool that generated it.
  set_target_properties(molink-core PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
  foreach(uvp_config ${CMAKE_CONFIGURATION_TYPES})
    string(TOUPPER "${uvp_config}" uvp_config_upper)
    set_target_properties(molink-core PROPERTIES
      "RUNTIME_OUTPUT_DIRECTORY_${uvp_config_upper}" "${CMAKE_BINARY_DIR}")
  endforeach()

  find_package(ZLIB MODULE QUIET)
  if(ZLIB_FOUND)
    target_compile_definitions(molink-core PRIVATE MOLINK_HAVE_ZLIB=1)
    target_link_libraries(molink-core PRIVATE ZLIB::ZLIB)
    message(STATUS "molink: zlib tile compression enabled")
  else()
    target_compile_definitions(molink-core PRIVATE MOLINK_HAVE_ZLIB=0)
    message(STATUS "molink: zlib not found; tile compression disabled")
  endif()

  # Plain `uv` in uvcpp's interface needs a search path on platforms where
  # libuv is not a system library (Windows, macOS).
  #
  # BEFORE matters: the archive bundles its own nlohmann/json.hpp and its
  # library was built against that copy, but vcpkg (pulled in by
  # libdatachannel) also installs one. If vcpkg's copy is compiled into our
  # objects, the ABI tag in every json type changes (v3_12_0 against the
  # archive's v3_11_3) and the link fails on uvcpp_json_dump/parse with no
  # hint as to why. Keep libuvcpp's headers in front.
  if(UVP_UVCPP_PREFIX)
    target_include_directories(molink-core BEFORE PRIVATE
      "${UVP_UVCPP_PREFIX}/include")
    target_link_directories(molink-core PRIVATE
      "${UVP_UVCPP_PREFIX}/lib" "${UVP_UVCPP_PREFIX}/bin")
    foreach(_uvinc "${UVP_UVCPP_PREFIX}/include" "${UVP_UVCPP_PREFIX}/include/libuv")
      if(EXISTS "${_uvinc}/uv.h")
        target_include_directories(molink-core PRIVATE "${_uvinc}")
      endif()
    endforeach()
  endif()

  # The P2P socket and timer use libuvcpp's own wrappers, so they run on the
  # same libuv instance as the rest of the core. UVP_LIBUV_TARGET is only set
  # for the pkg-config route, whose .pc may omit libuv from its Requires even
  # though the UDP relay transport calls uv_* directly.
  target_link_libraries(molink-core PRIVATE ${UVP_UVCPP_TARGET}
    ${UVP_LIBUV_TARGET} ${MOLINK_LIBJUICE_TARGET} ${CMAKE_DL_LIBS})

  # libuvcpp's installed libuvcpp.so depends on libllhttp.so in its own directory
  # but carries no RUNPATH of its own. The executable's default RUNPATH is not
  # inherited by indirect dependencies, so keep the linker's legacy RPATH (which
  # is inherited) for the build tree. Release packaging still bundles the shared
  # libraries explicitly.
  if(UNIX AND NOT APPLE)
    # $ORIGIN covers a core packaged beside its libraries; ../lib is the
    # /opt/molink/bin + /opt/molink/lib layout used by the .deb.
    target_link_options(molink-core PRIVATE "LINKER:--disable-new-dtags"
                                          "LINKER:-rpath,$ORIGIN"
                                          "LINKER:-rpath,$ORIGIN/../lib")
  elseif(APPLE)
    target_link_options(molink-core PRIVATE "LINKER:-rpath,@loader_path")
  endif()
endif()

# util.cpp classifies peer addresses through net::endpoint (one grammar for
# loopback and the LAN), so every test target that compiles util.cpp also has
# to compile net/endpoint.cpp and, on Windows, link Winsock for inet_pton.
function(molink_link_endpoint_text target)
  target_sources(${target} PRIVATE src/net/endpoint.cpp)
  if(WIN32)
    target_link_libraries(${target} PRIVATE ws2_32)
  endif()
endfunction()

# The protocol codec has no libuvcpp dependency, so its tests build and run
# even on a machine without a compatible libuvcpp.
add_executable(molink-core-protocol-test
  tests/frame_packet_test.cpp
  src/protocol/frame_packet.cpp
)
target_include_directories(molink-core-protocol-test PRIVATE src)
set_target_properties(molink-core-protocol-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
foreach(uvp_config ${CMAKE_CONFIGURATION_TYPES})
  string(TOUPPER "${uvp_config}" uvp_config_upper)
  set_target_properties(molink-core-protocol-test PROPERTIES
    "RUNTIME_OUTPUT_DIRECTORY_${uvp_config_upper}" "${CMAKE_BINARY_DIR}")
endforeach()

# The hello `protocol` field decides whether a session is allowed at all. The
# rule is a pure header so the protocol job can test it without libuvcpp.
add_executable(molink-core-hello-version-test
  tests/hello_version_test.cpp
)
target_include_directories(molink-core-hello-version-test PRIVATE src)
set_target_properties(molink-core-hello-version-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
foreach(uvp_config ${CMAKE_CONFIGURATION_TYPES})
  string(TOUPPER ${uvp_config} uvp_config_upper)
  set_target_properties(molink-core-hello-version-test PROPERTIES
    "RUNTIME_OUTPUT_DIRECTORY_${uvp_config_upper}" "${CMAKE_BINARY_DIR}")
endforeach()

enable_testing()
add_test(NAME protocol COMMAND molink-core-protocol-test)
add_test(NAME hello_version COMMAND molink-core-hello-version-test)

# The hello channel-set vocabulary decides what a session may carry. Pure
# header, so the protocol job tests it without libuvcpp.
add_executable(molink-core-channel-set-test
  tests/channel_set_test.cpp
)
target_include_directories(molink-core-channel-set-test PRIVATE src)
set_target_properties(molink-core-channel-set-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
foreach(uvp_config ${CMAKE_CONFIGURATION_TYPES})
  string(TOUPPER ${uvp_config} uvp_config_upper)
  set_target_properties(molink-core-channel-set-test PROPERTIES
    "RUNTIME_OUTPUT_DIRECTORY_${uvp_config_upper}" "${CMAKE_BINARY_DIR}")
endforeach()
add_test(NAME channel_set COMMAND molink-core-channel-set-test)

# Terminal packet bodies: the session channel and /ws/terminal share this
# framing, so round-trip and truncation rules are checked without a socket.
add_executable(molink-core-terminal-frame-test
  tests/terminal_frame_test.cpp
)
target_include_directories(molink-core-terminal-frame-test PRIVATE src)
set_target_properties(molink-core-terminal-frame-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
foreach(uvp_config ${CMAKE_CONFIGURATION_TYPES})
  string(TOUPPER ${uvp_config} uvp_config_upper)
  set_target_properties(molink-core-terminal-frame-test PROPERTIES
    "RUNTIME_OUTPUT_DIRECTORY_${uvp_config_upper}" "${CMAKE_BINARY_DIR}")
endforeach()
add_test(NAME terminal_frame COMMAND molink-core-terminal-frame-test)

# CIDR parsing and matching for the IP allowlist. Pure libc (inet_pton), so it
# builds and runs without libuvcpp.
add_executable(molink-core-ip-allowlist-test
  tests/ip_allowlist_test.cpp
  src/net/ip_allowlist.cpp
  src/net/endpoint.cpp
)
target_include_directories(molink-core-ip-allowlist-test PRIVATE src)
if(WIN32)
  # inet_pton lives in Winsock.
  target_link_libraries(molink-core-ip-allowlist-test PRIVATE ws2_32)
endif()
set_target_properties(molink-core-ip-allowlist-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
foreach(uvp_config ${CMAKE_CONFIGURATION_TYPES})
  string(TOUPPER "${uvp_config}" uvp_config_upper)
  set_target_properties(molink-core-ip-allowlist-test PROPERTIES
    "RUNTIME_OUTPUT_DIRECTORY_${uvp_config_upper}" "${CMAKE_BINARY_DIR}")
endforeach()
add_test(NAME ip_allowlist COMMAND molink-core-ip-allowlist-test)

# Endpoint text: host:port / [v6]:port / bare v6, plus loopback and private
# classification. Pure inet_pton and string work, so it needs no libuvcpp and
# runs on every CI host.
add_executable(molink-core-endpoint-test
  tests/endpoint_test.cpp
  src/net/endpoint.cpp
)
target_include_directories(molink-core-endpoint-test PRIVATE src)
if(WIN32)
  # inet_pton lives in Winsock.
  target_link_libraries(molink-core-endpoint-test PRIVATE ws2_32)
endif()
set_target_properties(molink-core-endpoint-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
foreach(uvp_config ${CMAKE_CONFIGURATION_TYPES})
  string(TOUPPER ${uvp_config} uvp_config_upper)
  set_target_properties(molink-core-endpoint-test PROPERTIES
    "RUNTIME_OUTPUT_DIRECTORY_${uvp_config_upper}" "${CMAKE_BINARY_DIR}")
endforeach()
add_test(NAME endpoint COMMAND molink-core-endpoint-test)

# Directory responses: the optional LAN `address` is parsed next to the public
# `host`, private-address classification is exact at every boundary, and the
# connect plan only adds a LAN hop when it can actually fall back. Needs
# <nlohmann/json.hpp> (from libuvcpp), so it lives under the core build.
if(MOLINK_BUILD_CORE)
add_executable(molink-core-discovery-test
  tests/discovery_beacon_test.cpp
  src/discovery.cpp
  src/net/discovery_beacon.cpp
  src/net/discovery_channel.cpp
  src/platform/net_addresses.cpp
  src/diag_log.cpp
  src/settings.cpp
  src/auth_state.cpp
  src/config.cpp
  src/download_root.cpp
  src/platform/platform_executable.cpp
  src/platform/platform_host.cpp
  src/platform/file_info.cpp
  src/identity.cpp
  src/totp.cpp
  src/util.cpp
)
molink_link_endpoint_text(molink-core-discovery-test)
target_include_directories(molink-core-discovery-test PRIVATE src)
if(UVP_UVCPP_PREFIX)
  # <nlohmann/json.hpp> comes with libuvcpp.
  target_include_directories(molink-core-discovery-test BEFORE PRIVATE
    "${UVP_UVCPP_PREFIX}/include")
endif()
target_link_libraries(molink-core-discovery-test PRIVATE ${UVP_UVCPP_TARGET})
if(WIN32)
  # inet_pton, the socket calls and the adapter walk; auth_state.cpp reads the
  # 2FA key's entropy through BCryptGenRandom and identity.cpp resolves the
  # config directory through the shell API.
  target_link_libraries(molink-core-discovery-test PRIVATE ws2_32 iphlpapi
    shell32 ole32 bcrypt)
endif()
set_target_properties(molink-core-discovery-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
add_test(NAME discovery COMMAND molink-core-discovery-test)

add_executable(molink-core-device-address-test
  tests/device_address_test.cpp
  src/net/device_address.cpp
  src/net/endpoint.cpp
)
target_include_directories(molink-core-device-address-test PRIVATE src)
if(UVP_UVCPP_PREFIX)
  target_include_directories(molink-core-device-address-test PRIVATE
    "${UVP_UVCPP_PREFIX}/include")
endif()
if(UVP_UVCPP_TARGET AND TARGET ${UVP_UVCPP_TARGET})
  get_target_property(_dev_inc ${UVP_UVCPP_TARGET} INTERFACE_INCLUDE_DIRECTORIES)
  if(_dev_inc)
    target_include_directories(molink-core-device-address-test PRIVATE ${_dev_inc})
  endif()
endif()
if(WIN32)
  # inet_pton lives in Winsock.
  target_link_libraries(molink-core-device-address-test PRIVATE ws2_32)
endif()
set_target_properties(molink-core-device-address-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
foreach(uvp_config ${CMAKE_CONFIGURATION_TYPES})
  string(TOUPPER "${uvp_config}" uvp_config_upper)
  set_target_properties(molink-core-device-address-test PROPERTIES
    "RUNTIME_OUTPUT_DIRECTORY_${uvp_config_upper}" "${CMAKE_BINARY_DIR}")
endforeach()
add_test(NAME device_address COMMAND molink-core-device-address-test)
endif()  # MOLINK_BUILD_CORE

# Host-only outbound policy: a normal install keeps every target, a host-only
# one permits loopback self-connections only, and the refusal carries the
# documented error code and log fields. Pure logic plus the logger.
add_executable(molink-core-outbound-policy-test
  tests/outbound_policy_test.cpp
  src/net/outbound_policy.cpp
  src/diag_log.cpp
)
target_include_directories(molink-core-outbound-policy-test PRIVATE src)
set_target_properties(molink-core-outbound-policy-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
foreach(uvp_config ${CMAKE_CONFIGURATION_TYPES})
  string(TOUPPER "${uvp_config}" uvp_config_upper)
  set_target_properties(molink-core-outbound-policy-test PROPERTIES
    "RUNTIME_OUTPUT_DIRECTORY_${uvp_config_upper}" "${CMAKE_BINARY_DIR}")
endforeach()
add_test(NAME outbound_policy COMMAND molink-core-outbound-policy-test)

# Settings persistence: the host-side port-forward opt-in starts off, reaches
# the live auth_state value the /api/settings GET reads, and round-trips through
# the settings file without disturbing neighbouring flags.
add_executable(molink-core-settings-test
  tests/settings_test.cpp
  src/settings.cpp
  src/auth_state.cpp
  src/config.cpp
  src/download_root.cpp
  src/platform/platform_executable.cpp
  src/platform/platform_host.cpp
  src/platform/file_info.cpp
  src/identity.cpp
  src/totp.cpp
  src/util.cpp
)
molink_link_endpoint_text(molink-core-settings-test)
target_include_directories(molink-core-settings-test PRIVATE src)
if(WIN32)
  # identity.cpp resolves the config directory through the shell API;
  # auth_state.cpp reads the 2FA key's entropy through BCryptGenRandom.
  target_link_libraries(molink-core-settings-test PRIVATE shell32 ole32 bcrypt)
endif()
if(MINGW AND CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND
   CMAKE_CXX_COMPILER_VERSION VERSION_LESS 9)
  target_link_libraries(molink-core-settings-test PRIVATE stdc++fs)
endif()
set_target_properties(molink-core-settings-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
foreach(uvp_config ${CMAKE_CONFIGURATION_TYPES})
  string(TOUPPER "${uvp_config}" uvp_config_upper)
  set_target_properties(molink-core-settings-test PROPERTIES
    "RUNTIME_OUTPUT_DIRECTORY_${uvp_config_upper}" "${CMAKE_BINARY_DIR}")
endforeach()
add_test(NAME settings COMMAND molink-core-settings-test)

# In-process crash dump: a forked child raises SIGSEGV and the installed
# handler must leave a non-empty report with the signal name and raw frame
# addresses. Windows has no fork; the test prints a skip reason and exits 77.
add_executable(molink-core-crash-dump-test
  tests/crash_dump_test.cpp
  src/crash_dump.cpp
  src/platform/crash_dump_windows.cpp
  src/platform/crash_dump_posix.cpp
)
target_include_directories(molink-core-crash-dump-test PRIVATE src)
if(WIN32)
  target_link_libraries(molink-core-crash-dump-test PRIVATE dbghelp)
endif()
if(MINGW AND CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND
   CMAKE_CXX_COMPILER_VERSION VERSION_LESS 9)
  target_link_libraries(molink-core-crash-dump-test PRIVATE stdc++fs)
endif()
set_target_properties(molink-core-crash-dump-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
foreach(uvp_config ${CMAKE_CONFIGURATION_TYPES})
  string(TOUPPER "${uvp_config}" uvp_config_upper)
  set_target_properties(molink-core-crash-dump-test PROPERTIES
    "RUNTIME_OUTPUT_DIRECTORY_${uvp_config_upper}" "${CMAKE_BINARY_DIR}")
endforeach()
add_test(NAME crash_dump COMMAND molink-core-crash-dump-test)
set_tests_properties(crash_dump PROPERTIES SKIP_RETURN_CODE 77)

# Storage root for received files: default per platform, device/date layout,
# unique names, and the validation /api/settings applies before persisting.
# Pure path code, so this target does not need libuvcpp.
add_executable(molink-core-download-root-test
  tests/download_root_test.cpp
  src/download_root.cpp
  src/platform/platform_executable.cpp
  src/platform/file_info.cpp
)
target_include_directories(molink-core-download-root-test PRIVATE src)
if(MINGW AND CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND
   CMAKE_CXX_COMPILER_VERSION VERSION_LESS 9)
  target_link_libraries(molink-core-download-root-test PRIVATE stdc++fs)
endif()
set_target_properties(molink-core-download-root-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
foreach(uvp_config ${CMAKE_CONFIGURATION_TYPES})
  string(TOUPPER "${uvp_config}" uvp_config_upper)
  set_target_properties(molink-core-download-root-test PROPERTIES
    "RUNTIME_OUTPUT_DIRECTORY_${uvp_config_upper}" "${CMAKE_BINARY_DIR}")
endforeach()
add_test(NAME download_root COMMAND molink-core-download-root-test)

# Self-update rules: version ordering, release/asset parsing, the artifact
# chosen for each install shape, digest verification and installer command
# lines. No network and no installation: the service that performs those is
# not linked here.
# update_logic.cpp needs <nlohmann/json.hpp>, which arrives with libuvcpp. The
# protocol job configures with MOLINK_BUILD_CORE=OFF and has no uvcpp at all, so
# this target lives under the same switch: it runs in every core build, and the
# protocol job keeps its stock-runner build.
if(MOLINK_BUILD_CORE)
add_executable(molink-core-update-logic-test
  tests/update_logic_test.cpp
  src/update_logic.cpp
)
target_include_directories(molink-core-update-logic-test PRIVATE src)
# <nlohmann/json.hpp> arrives with the uvcpp package; reuse that target's
# include dirs. Only core builds get here (see the MOLINK_BUILD_CORE guard),
# so UVP_UVCPP_TARGET is always defined.
if(UVP_UVCPP_TARGET AND TARGET ${UVP_UVCPP_TARGET})
  get_target_property(_upd_inc ${UVP_UVCPP_TARGET} INTERFACE_INCLUDE_DIRECTORIES)
  if(_upd_inc)
    target_include_directories(molink-core-update-logic-test PRIVATE ${_upd_inc})
  endif()
endif()
target_compile_definitions(molink-core-update-logic-test PRIVATE
  MOLINK_UPDATE_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/data")
set_target_properties(molink-core-update-logic-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
foreach(uvp_config ${CMAKE_CONFIGURATION_TYPES})
  string(TOUPPER "${uvp_config}" uvp_config_upper)
  set_target_properties(molink-core-update-logic-test PROPERTIES
    "RUNTIME_OUTPUT_DIRECTORY_${uvp_config_upper}" "${CMAKE_BINARY_DIR}")
endforeach()
add_test(NAME update_logic COMMAND molink-core-update-logic-test)
endif()  # MOLINK_BUILD_CORE

# check() end-to-end against a local HTTP server that serves the fake GitHub
# response. The test never calls apply(): no download and no install run.
if(MOLINK_BUILD_CORE)
  add_executable(molink-core-update-service-test
    tests/update_service_test.cpp
    src/update_service.cpp
    src/update_http.cpp
    src/update_logic.cpp
    src/platform/update_environment.cpp
    src/platform/platform_executable.cpp
    src/platform/platform_host.cpp
    src/platform/child_process.cpp
    src/platform/file_mode.cpp
  )
  target_include_directories(molink-core-update-service-test PRIVATE src)
  if(UVP_UVCPP_PREFIX)
    target_include_directories(molink-core-update-service-test BEFORE PRIVATE
      "${UVP_UVCPP_PREFIX}/include")
    target_link_directories(molink-core-update-service-test PRIVATE
      "${UVP_UVCPP_PREFIX}/lib" "${UVP_UVCPP_PREFIX}/bin")
  endif()
  if(UVP_UVCPP_TARGET AND TARGET ${UVP_UVCPP_TARGET})
    get_target_property(_upd_inc ${UVP_UVCPP_TARGET} INTERFACE_INCLUDE_DIRECTORIES)
    if(_upd_inc)
      target_include_directories(molink-core-update-service-test PRIVATE ${_upd_inc})
    endif()
  endif()

  target_compile_definitions(molink-core-update-service-test PRIVATE
    MOLINK_UPDATE_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/data")
  target_link_libraries(molink-core-update-service-test PRIVATE
    ${UVP_UVCPP_TARGET})
  if(WIN32)
    target_link_libraries(molink-core-update-service-test PRIVATE ws2_32)
  endif()
  if(MINGW AND CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND
     CMAKE_CXX_COMPILER_VERSION VERSION_LESS 9)
    target_link_libraries(molink-core-update-service-test PRIVATE stdc++fs)
  endif()
  set_target_properties(molink-core-update-service-test PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}"
    BUILD_RPATH "${UVP_UVCPP_LIBDIR}")
  foreach(uvp_config ${CMAKE_CONFIGURATION_TYPES})
    string(TOUPPER "${uvp_config}" uvp_config_upper)
    set_target_properties(molink-core-update-service-test PROPERTIES
      "RUNTIME_OUTPUT_DIRECTORY_${uvp_config_upper}" "${CMAKE_BINARY_DIR}")
  endforeach()
  add_test(NAME update_service COMMAND molink-core-update-service-test)
  set_tests_properties(update_service PROPERTIES SKIP_RETURN_CODE 77)
endif()

# Install-shape detection moved out of update_service.cpp: the OS is a parameter
# and every OS call is a probe, so the Windows and macOS rules are asserted on
# a Linux host instead of only compiled there.
add_executable(molink-core-platform-update-environment-test
  tests/update_environment_test.cpp
  src/platform/update_environment.cpp
  src/platform/child_process.cpp
)
target_include_directories(molink-core-platform-update-environment-test
  PRIVATE src)
set_target_properties(molink-core-platform-update-environment-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
foreach(uvp_config ${CMAKE_CONFIGURATION_TYPES})
  string(TOUPPER ${uvp_config} uvp_config_upper)
  set_target_properties(molink-core-platform-update-environment-test PROPERTIES
    "RUNTIME_OUTPUT_DIRECTORY_${uvp_config_upper}" "${CMAKE_BINARY_DIR}")
endforeach()
add_test(NAME platform_update_environment
  COMMAND molink-core-platform-update-environment-test)

# Live network test for the updater's HTTPS path: the GitHub release API, the
# asset redirect and the asset host itself. It needs the public internet, so it
# exits 77 (ctest SKIP) unless MOLINK_NET_TESTS=1. The same update_http::get()
# the updater calls is exercised, so a regression in redirects, TLS setup or the
# retry loop shows up here rather than in the release.
if(MOLINK_BUILD_CORE)
  add_executable(molink-core-update-network-test
    tests/update_network_test.cpp
    src/update_http.cpp
  )
  target_include_directories(molink-core-update-network-test PRIVATE src)
  # Bare `uv` in uvcpp's interface is not on the default search path on macOS,
  # where libuv is installed into the same prefix as libuvcpp.
  if(UVP_UVCPP_PREFIX)
    target_include_directories(molink-core-update-network-test BEFORE PRIVATE
      "${UVP_UVCPP_PREFIX}/include")
    target_link_directories(molink-core-update-network-test PRIVATE
      "${UVP_UVCPP_PREFIX}/lib" "${UVP_UVCPP_PREFIX}/bin")
  endif()
  if(UVP_UVCPP_TARGET AND TARGET ${UVP_UVCPP_TARGET})
    get_target_property(_net_inc ${UVP_UVCPP_TARGET} INTERFACE_INCLUDE_DIRECTORIES)
    if(_net_inc)
      target_include_directories(molink-core-update-network-test PRIVATE ${_net_inc})
    endif()
    target_link_libraries(molink-core-update-network-test PRIVATE ${UVP_UVCPP_TARGET})
  endif()
  # The raw TLS report is a diagnostic only. Link OpenSSL when the build has
  # it; the test then prints SNI, ALPN and the OpenSSL error string. Without
  # it the production GET path (which pins http/1.1 inside libuvcpp) is still
  # tested.
  find_package(OpenSSL QUIET)
  if(OpenSSL_FOUND)
    target_link_libraries(molink-core-update-network-test PRIVATE
      OpenSSL::SSL OpenSSL::Crypto)
    target_compile_definitions(molink-core-update-network-test PRIVATE
      MOLINK_NET_TEST_OPENSSL=1)
  endif()
  if(WIN32)
    target_link_libraries(molink-core-update-network-test PRIVATE ws2_32)
  endif()
  if(MINGW AND CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND
     CMAKE_CXX_COMPILER_VERSION VERSION_LESS 9)
    target_link_libraries(molink-core-update-network-test PRIVATE stdc++fs)
  endif()
  set_target_properties(molink-core-update-network-test PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}"
    BUILD_RPATH "${UVP_UVCPP_LIBDIR}")
  foreach(uvp_config ${CMAKE_CONFIGURATION_TYPES})
    string(TOUPPER "${uvp_config}" uvp_config_upper)
    set_target_properties(molink-core-update-network-test PROPERTIES
      "RUNTIME_OUTPUT_DIRECTORY_${uvp_config_upper}" "${CMAKE_BINARY_DIR}")
  endforeach()
  add_test(NAME update_network COMMAND molink-core-update-network-test)
  set_tests_properties(update_network PROPERTIES SKIP_RETURN_CODE 77)
endif()

# TCP port forwarding: mapping persistence, a real local listener paired with a
# fake session bridge, byte counters, port release and the capability gate.
# The module uses plain BSD/Winsock sockets, so this target does not need
# libuvcpp.
add_executable(molink-core-port-forward-test
  tests/port_forward_test.cpp
  src/port_forward.cpp
  src/portmap_api.cpp
  src/transport/port_forward_bridge.cpp
  src/protocol/frame_packet.cpp
  src/diag_log.cpp
)
target_include_directories(molink-core-port-forward-test PRIVATE src)
if(WIN32)
  target_link_libraries(molink-core-port-forward-test PRIVATE ws2_32 iphlpapi)
endif()
if(MINGW AND CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND
   CMAKE_CXX_COMPILER_VERSION VERSION_LESS 9)
  target_link_libraries(molink-core-port-forward-test PRIVATE stdc++fs)
endif()
set_target_properties(molink-core-port-forward-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
foreach(uvp_config ${CMAKE_CONFIGURATION_TYPES})
  string(TOUPPER "${uvp_config}" uvp_config_upper)
  set_target_properties(molink-core-port-forward-test PROPERTIES
    "RUNTIME_OUTPUT_DIRECTORY_${uvp_config_upper}" "${CMAKE_BINARY_DIR}")
endforeach()
add_test(NAME port_forward COMMAND molink-core-port-forward-test)

# Diagnostic log rotation, retention, tailing and redaction. Pure filesystem
# plus a fake clock, so it builds without libuvcpp.
add_executable(molink-core-diag-log-test
  tests/diag_log_test.cpp
  src/diag_log.cpp
)
target_include_directories(molink-core-diag-log-test PRIVATE src)
set_target_properties(molink-core-diag-log-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
foreach(uvp_config ${CMAKE_CONFIGURATION_TYPES})
  string(TOUPPER "${uvp_config}" uvp_config_upper)
  set_target_properties(molink-core-diag-log-test PROPERTIES
    "RUNTIME_OUTPUT_DIRECTORY_${uvp_config_upper}" "${CMAKE_BINARY_DIR}")
endforeach()
add_test(NAME diag_log COMMAND molink-core-diag-log-test)

# Reconnect pacing for the directory pending poll. Header-only, no backend
# dependency, no clock: the test passes explicit timestamps.
add_executable(molink-core-pending-pace-test
  tests/pending_pace_test.cpp
)
target_include_directories(molink-core-pending-pace-test PRIVATE src)
set_target_properties(molink-core-pending-pace-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
foreach(uvp_config ${CMAKE_CONFIGURATION_TYPES})
  string(TOUPPER "${uvp_config}" uvp_config_upper)
  set_target_properties(molink-core-pending-pace-test PROPERTIES
    "RUNTIME_OUTPUT_DIRECTORY_${uvp_config_upper}" "${CMAKE_BINARY_DIR}")
endforeach()
add_test(NAME pending_pace COMMAND molink-core-pending-pace-test)

# Keep-alive reuse, address-family demotion and the preemptive-reconnect
# budget. The decisions are header-only and, unlike the stage helpers, do not
# include <uv.h>: the family classifier reuses net/endpoint.cpp, so this test
# runs without libuv.
add_executable(molink-core-directory-keepalive-test
  tests/directory_keepalive_test.cpp
  src/net/endpoint.cpp
)
target_include_directories(molink-core-directory-keepalive-test PRIVATE src)
if(WIN32)
  # inet_pton lives in Winsock.
  target_link_libraries(molink-core-directory-keepalive-test PRIVATE ws2_32)
endif()
set_target_properties(molink-core-directory-keepalive-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
foreach(uvp_config ${CMAKE_CONFIGURATION_TYPES})
  string(TOUPPER "${uvp_config}" uvp_config_upper)
  set_target_properties(molink-core-directory-keepalive-test PROPERTIES
    "RUNTIME_OUTPUT_DIRECTORY_${uvp_config_upper}" "${CMAKE_BINARY_DIR}")
endforeach()
add_test(NAME directory_keepalive
  COMMAND molink-core-directory-keepalive-test)

# The relay timing line on the incoming path. Header-only formatter, no
# networking: the p2p test fake would not make the split any clearer.
add_executable(molink-core-relay-timing-test
  tests/relay_timing_test.cpp
)
target_include_directories(molink-core-relay-timing-test PRIVATE src)
set_target_properties(molink-core-relay-timing-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
foreach(uvp_config ${CMAKE_CONFIGURATION_TYPES})
  string(TOUPPER "${uvp_config}" uvp_config_upper)
  set_target_properties(molink-core-relay-timing-test PROPERTIES
    "RUNTIME_OUTPUT_DIRECTORY_${uvp_config_upper}" "${CMAKE_BINARY_DIR}")
endforeach()
add_test(NAME relay_timing COMMAND molink-core-relay-timing-test)

# Host PTY, the 1 MiB output ring and the session bookkeeping. The backend is
# two translation units — platform/pty_posix.cpp and platform/pty_windows.cpp —
# each guarded so the other platform compiles it empty. Both are listed here so
# the Windows job builds the ConPTY half; the test itself needs a POSIX PTY and
# is only registered there.
add_executable(molink-core-terminal-test
  tests/terminal_test.cpp
  src/platform/pty_posix.cpp
  src/platform/pty_windows.cpp
  src/terminal/terminal_service.cpp
  src/diag_log.cpp
)
target_include_directories(molink-core-terminal-test PRIVATE src)
if(WIN32)
  target_link_libraries(molink-core-terminal-test PRIVATE
    ws2_32 iphlpapi advapi32 wtsapi32)
endif()
set_target_properties(molink-core-terminal-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
foreach(uvp_config ${CMAKE_CONFIGURATION_TYPES})
  string(TOUPPER "${uvp_config}" uvp_config_upper)
  set_target_properties(molink-core-terminal-test PROPERTIES
    "RUNTIME_OUTPUT_DIRECTORY_${uvp_config_upper}" "${CMAKE_BINARY_DIR}")
endforeach()
if(UNIX)
  add_test(NAME terminal COMMAND molink-core-terminal-test)
endif()

# The native client's diagnostics keep the same daily file name, retention,
# 32 MiB roll and redaction as the core, plus the level gate. No Win32: the
# Windows file calls are compiled only on Windows, and the Linux job exercises
# the POSIX path against the same behaviour.
add_executable(molink-core-native-diag-test
  tests/native_diag_test.cpp
  "${CMAKE_CURRENT_SOURCE_DIR}/../shell/windows/native_diag.cpp"
)
target_include_directories(molink-core-native-diag-test PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/../shell/windows")
set_target_properties(molink-core-native-diag-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
foreach(uvp_config ${CMAKE_CONFIGURATION_TYPES})
  string(TOUPPER "${uvp_config}" uvp_config_upper)
  set_target_properties(molink-core-native-diag-test PROPERTIES
    "RUNTIME_OUTPUT_DIRECTORY_${uvp_config_upper}" "${CMAKE_BINARY_DIR}")
endforeach()
add_test(NAME native_diag COMMAND molink-core-native-diag-test)

# Which failures reach the session banner and which belong to a toast. Pure
# headers: the native shell compiles the same source into its Windows build.
add_executable(molink-core-error-policy-test
  tests/error_policy_test.cpp
  "${CMAKE_CURRENT_SOURCE_DIR}/../shell/windows/error_policy.cpp"
)
target_include_directories(molink-core-error-policy-test PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/../shell/windows")
set_target_properties(molink-core-error-policy-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
add_test(NAME error_policy COMMAND molink-core-error-policy-test)

# The native shell's proxy query. The relay fallback depends on `relay=only`
# reaching /ws/connect, so the query is pinned by a pure-header test.
add_executable(molink-core-session-path-test
  tests/session_path_test.cpp
)
target_include_directories(molink-core-session-path-test PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/../shell/windows")
set_target_properties(molink-core-session-path-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
add_test(NAME session_path COMMAND molink-core-session-path-test)

# A locked host names the lock instead of blaming the verification code; the
# rule is a pure header so it is tested without the controller.
add_executable(molink-core-session-auth-test
  tests/session_auth_test.cpp
  src/lock_state.cpp
  src/util.cpp
  src/identity.cpp
  src/config.cpp
)
molink_link_endpoint_text(molink-core-session-auth-test)
target_include_directories(molink-core-session-auth-test PRIVATE src)
set_target_properties(molink-core-session-auth-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
add_test(NAME session_auth COMMAND molink-core-session-auth-test)

# The disconnected overlay's countdown must use the Web's retry schedule.
add_executable(molink-core-reconnect-policy-test
  tests/reconnect_policy_test.cpp
  "${CMAKE_CURRENT_SOURCE_DIR}/../shell/windows/reconnect_policy.cpp"
)
target_include_directories(molink-core-reconnect-policy-test PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/../shell/windows")
set_target_properties(molink-core-reconnect-policy-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
add_test(NAME reconnect_policy COMMAND molink-core-reconnect-policy-test)

# The native viewer's tile-repair planner and slow-frame watermark rules are
# pure headers so the Linux tests and the Windows shell run the same logic.
add_executable(molink-core-native-tile-repair-test
  tests/native_tile_repair_test.cpp
)
target_include_directories(molink-core-native-tile-repair-test PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/../shell/windows")
set_target_properties(molink-core-native-tile-repair-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
add_test(NAME native_tile_repair COMMAND molink-core-native-tile-repair-test)

add_executable(molink-core-native-slow-frame-watch-test
  tests/native_slow_frame_watch_test.cpp
)
target_include_directories(molink-core-native-slow-frame-watch-test PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/../shell/windows")
set_target_properties(molink-core-native-slow-frame-watch-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
add_test(NAME native_slow_frame_watch
  COMMAND molink-core-native-slow-frame-watch-test)

# Rectangle merging is pure computation: no libuvcpp and no AV1 SDK needed.
add_executable(molink-core-dirty-rects-test
  tests/dirty_rects_test.cpp
  src/capture/dirty_rects.cpp
)
target_include_directories(molink-core-dirty-rects-test PRIVATE src)
set_target_properties(molink-core-dirty-rects-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
foreach(uvp_config ${CMAKE_CONFIGURATION_TYPES})
  string(TOUPPER "${uvp_config}" uvp_config_upper)
  set_target_properties(molink-core-dirty-rects-test PROPERTIES
    "RUNTIME_OUTPUT_DIRECTORY_${uvp_config_upper}" "${CMAKE_BINARY_DIR}")
endforeach()
add_test(NAME dirty_rects COMMAND molink-core-dirty-rects-test)

# Cursor bitmaps arrive premultiplied (Windows DIB, CGBitmapContext) and the
# wire wants straight RGBA; this pins the rounding, the row pitch and the shape
# hash the host uses to decide whether to resend the cursor at all.
add_executable(molink-core-cursor-pixels-test
  tests/cursor_pixels_test.cpp
  src/capture/cursor_pixels.cpp
)
target_include_directories(molink-core-cursor-pixels-test PRIVATE src)
set_target_properties(molink-core-cursor-pixels-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
foreach(uvp_config ${CMAKE_CONFIGURATION_TYPES})
  string(TOUPPER "${uvp_config}" uvp_config_upper)
  set_target_properties(molink-core-cursor-pixels-test PROPERTIES
    "RUNTIME_OUTPUT_DIRECTORY_${uvp_config_upper}" "${CMAKE_BINARY_DIR}")
endforeach()
add_test(NAME cursor_pixels COMMAND molink-core-cursor-pixels-test)

# The display-awake request is pure bookkeeping that ends in an OS call; the
# test pins the state contract the capture loop depends on.
add_executable(molink-core-display-awake-test
  tests/display_awake_test.cpp
  src/platform/platform_display_awake.cpp
)
target_include_directories(molink-core-display-awake-test PRIVATE src)
if(APPLE)
  target_link_libraries(molink-core-display-awake-test PRIVATE
    "-framework IOKit" "-framework CoreFoundation")
endif()
set_target_properties(molink-core-display-awake-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
add_test(NAME display_awake COMMAND molink-core-display-awake-test)

# The secure-desktop debounce is the rule that decides when the capture source
# is rebuilt for a lock or a UAC prompt; it is pure, so the test drives it
# sample by sample without a display server.
add_executable(molink-core-secure-desktop-watch-test
  tests/secure_desktop_watch_test.cpp
  src/platform/secure_desktop_watch.cpp
)
target_include_directories(molink-core-secure-desktop-watch-test PRIVATE src)
set_target_properties(molink-core-secure-desktop-watch-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
add_test(NAME secure_desktop_watch COMMAND molink-core-secure-desktop-watch-test)

add_executable(molink-core-replay-policy-test
  tests/replay_policy_test.cpp
)
target_include_directories(molink-core-replay-policy-test PRIVATE src)
set_target_properties(molink-core-replay-policy-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
add_test(NAME replay_policy COMMAND molink-core-replay-policy-test)

add_executable(molink-core-tile-pack-dp-test
  tests/tile_pack_dp_test.cpp
)
target_include_directories(molink-core-tile-pack-dp-test PRIVATE src)
set_target_properties(molink-core-tile-pack-dp-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
add_test(NAME tile_pack_dp COMMAND molink-core-tile-pack-dp-test)

# Sampling -> encoding waterline: the queue never encodes twice, drains to
# newest when the encoder is slow, keeps depth 3..5 when it is fast, and
# forces the newest frame when the backlog is older than one second.
add_executable(molink-core-pacing-policy-test
  tests/pacing_policy_test.cpp
)
target_include_directories(molink-core-pacing-policy-test PRIVATE src)
set_target_properties(molink-core-pacing-policy-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
add_test(NAME pacing_policy COMMAND molink-core-pacing-policy-test)

# video_push.h is included after <windows.h> in api.cpp, where min/max are
# macros: this unit reproduces that order so the header cannot regress into a
# Windows-only build failure.
add_executable(molink-core-video-push-include-order-test
  tests/video_push_include_order_test.cpp
)
target_include_directories(molink-core-video-push-include-order-test PRIVATE src)
set_target_properties(molink-core-video-push-include-order-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
add_test(NAME video_push_include_order COMMAND molink-core-video-push-include-order-test)

# The frame-budget adaptation is pure arithmetic: no encoder required.
add_executable(molink-core-frame-budget-test
  tests/frame_budget_test.cpp
)
target_include_directories(molink-core-frame-budget-test PRIVATE src)
set_target_properties(molink-core-frame-budget-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
add_test(NAME frame_budget COMMAND molink-core-frame-budget-test)

# Absolute-deadline capture pacing: no drift by encode time, no catch-up burst.
add_executable(molink-core-frame-schedule-test
  tests/frame_schedule_test.cpp
)
target_include_directories(molink-core-frame-schedule-test PRIVATE src)
set_target_properties(molink-core-frame-schedule-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
add_test(NAME frame_schedule COMMAND molink-core-frame-schedule-test)

# Audio hub: silence gate, integer downmix and the shared per-packet buffer.
# A fake source and an injected clock keep this independent of libuvcpp and of
# a real WASAPI device.
add_executable(molink-core-audio-test
  tests/audio_test.cpp
  src/audio/audio.cpp
  src/audio/opus_encoder_posix.cpp
  src/audio/opus_encoder_win32.cpp
)
target_include_directories(molink-core-audio-test PRIVATE src)
target_link_libraries(molink-core-audio-test PRIVATE ${CMAKE_DL_LIBS})
set_target_properties(molink-core-audio-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
foreach(uvp_config ${CMAKE_CONFIGURATION_TYPES})
  string(TOUPPER "${uvp_config}" uvp_config_upper)
  set_target_properties(molink-core-audio-test PROPERTIES
    "RUNTIME_OUTPUT_DIRECTORY_${uvp_config_upper}" "${CMAKE_BINARY_DIR}")
endforeach()
add_test(NAME audio COMMAND molink-core-audio-test)

# Opus encoder: framing, bitrate and a round trip through libopus itself.
add_executable(molink-core-opus-test
  tests/opus_test.cpp
  src/audio/audio.cpp
  src/audio/opus_encoder_posix.cpp
  src/audio/opus_encoder_win32.cpp
)
target_include_directories(molink-core-opus-test PRIVATE src)
target_link_libraries(molink-core-opus-test PRIVATE ${CMAKE_DL_LIBS})
set_target_properties(molink-core-opus-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
foreach(uvp_config ${CMAKE_CONFIGURATION_TYPES})
  string(TOUPPER "${uvp_config}" uvp_config_upper)
  set_target_properties(molink-core-opus-test PROPERTIES
    "RUNTIME_OUTPUT_DIRECTORY_${uvp_config_upper}" "${CMAKE_BINARY_DIR}")
endforeach()
add_test(NAME opus COMMAND molink-core-opus-test)
set_tests_properties(opus PROPERTIES SKIP_RETURN_CODE 77)

# Linux loopback capture: with a sound server present this records the monitor
# of the default sink; without one it must report "not available" cleanly. The
# client is opened at runtime, so the target only needs the dl loader.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  add_executable(molink-core-pulse-audio-test
    tests/pulse_audio_test.cpp
    src/audio/pulse_audio.cpp
  )
  target_include_directories(molink-core-pulse-audio-test PRIVATE src)
  target_link_libraries(molink-core-pulse-audio-test PRIVATE ${CMAKE_DL_LIBS})
  set_target_properties(molink-core-pulse-audio-test PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
  add_test(NAME pulse_audio COMMAND molink-core-pulse-audio-test)
endif()

# The media pipeline window: injected clock, fake samples, and the exact
# percentiles/counters the video.pipeline line reports.
add_executable(molink-core-pipeline-stats-test
  tests/pipeline_stats_test.cpp
  src/capture/pipeline_stats.cpp
)
target_include_directories(molink-core-pipeline-stats-test PRIVATE src)
set_target_properties(molink-core-pipeline-stats-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
add_test(NAME pipeline_stats COMMAND molink-core-pipeline-stats-test)

# Damage rectangles: the union of the notify events, the clip against the
# screen, the threshold between a partial read and a full one, and the copy
# that drops a patch into the frame. Header-only, so the test builds nothing
# but itself.
add_executable(molink-core-damage-region-test
  tests/damage_region_test.cpp
)
target_include_directories(molink-core-damage-region-test PRIVATE src)
set_target_properties(molink-core-damage-region-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
add_test(NAME damage_region COMMAND molink-core-damage-region-test)

# Input event validation and the legacy key aliases. Pure platform-neutral
# code: a fake injector checks every rejected path still carries a message.
add_executable(molink-core-input-event-test
  tests/input_event_test.cpp
  src/input/input_event.cpp
  src/input/key_alias.cpp
  src/input/keymap.cpp
)
target_include_directories(molink-core-input-event-test PRIVATE src)
set_target_properties(molink-core-input-event-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
foreach(uvp_config ${CMAKE_CONFIGURATION_TYPES})
  string(TOUPPER "${uvp_config}" uvp_config_upper)
  set_target_properties(molink-core-input-event-test PROPERTIES
    "RUNTIME_OUTPUT_DIRECTORY_${uvp_config_upper}" "${CMAKE_BINARY_DIR}")
endforeach()
add_test(NAME input_event COMMAND molink-core-input-event-test)

# The proxy that decides which of two injectors takes a call on Windows. It is
# header-only and platform-neutral, so the fakes are the whole fixture -- and
# every method it forgets answers with the interface default instead of the
# backend's, which is what hid pointer lock and the lock-key alignment on
# Windows. Reaching the methods through `input_injector&` is what makes the
# wrapper itself the thing under test.
add_executable(molink-core-adaptive-input-test
  tests/adaptive_input_test.cpp
)
target_include_directories(molink-core-adaptive-input-test PRIVATE src)
set_target_properties(molink-core-adaptive-input-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
foreach(uvp_config ${CMAKE_CONFIGURATION_TYPES})
  string(TOUPPER "${uvp_config}" uvp_config_upper)
  set_target_properties(molink-core-adaptive-input-test PROPERTIES
    "RUNTIME_OUTPUT_DIRECTORY_${uvp_config_upper}" "${CMAKE_BINARY_DIR}")
endforeach()
add_test(NAME adaptive_input COMMAND molink-core-adaptive-input-test)

# Every KeyboardEvent.code the host understands, resolved for all three
# platforms. Pure data: the Windows table is checked against the real VK_
# constants on Windows, and the same table is exercised on Linux so a missing
# entry fails CI before it reaches a user's keypad.
add_executable(molink-core-keymap-test
  tests/keymap_test.cpp
  src/input/keymap.cpp
  src/input/key_alias.cpp
  src/input/text_encoding.cpp
)
target_include_directories(molink-core-keymap-test PRIVATE src)
set_target_properties(molink-core-keymap-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
foreach(uvp_config ${CMAKE_CONFIGURATION_TYPES})
  string(TOUPPER "${uvp_config}" uvp_config_upper)
  set_target_properties(molink-core-keymap-test PROPERTIES
    "RUNTIME_OUTPUT_DIRECTORY_${uvp_config_upper}" "${CMAKE_BINARY_DIR}")
endforeach()
add_test(NAME keymap COMMAND molink-core-keymap-test)

# Which held button owns a drag. Header-only and platform-neutral: the macOS
# injector asks it on every motion to choose between kCGEventMouseMoved and a
# *MouseDragged class, and a regression here would silently stop drags on Macs.
add_executable(molink-core-pointer-buttons-test
  tests/pointer_buttons_test.cpp
)
target_include_directories(molink-core-pointer-buttons-test PRIVATE src)
set_target_properties(molink-core-pointer-buttons-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
foreach(uvp_config ${CMAKE_CONFIGURATION_TYPES})
  string(TOUPPER "${uvp_config}" uvp_config_upper)
  set_target_properties(molink-core-pointer-buttons-test PROPERTIES
    "RUNTIME_OUTPUT_DIRECTORY_${uvp_config_upper}" "${CMAKE_BINARY_DIR}")
endforeach()
add_test(NAME pointer_buttons COMMAND molink-core-pointer-buttons-test)

# Box averaging for large tile strips: pure pixel arithmetic.
# Clipboard staging for "remote file -> local clipboard": file naming, offset
# rules and the apply call. No libuvcpp or clipboard backend is linked; the
# test supplies a fake clipboard_service.
add_executable(molink-core-clipboard-stage-test
  tests/clipboard_stage_test.cpp
  src/clipboard_stage.cpp
)
target_include_directories(molink-core-clipboard-stage-test PRIVATE src)
set_target_properties(molink-core-clipboard-stage-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
add_test(NAME clipboard_stage COMMAND molink-core-clipboard-stage-test)

# The viewer -> host clipboard counters behind /api/stats: one shared
# instance, monotonic increments, a test-only reset. Header-only, so the test
# needs the header and nothing else.
add_executable(molink-core-clipboard-counters-test
  tests/clipboard_counters_test.cpp
)
target_include_directories(molink-core-clipboard-counters-test PRIVATE src)
find_package(Threads REQUIRED)
target_link_libraries(molink-core-clipboard-counters-test PRIVATE
  Threads::Threads)
set_target_properties(molink-core-clipboard-counters-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
add_test(NAME clipboard_counters
  COMMAND molink-core-clipboard-counters-test)

# One host copy is announced once: the rules that recognise the watcher, the
# safety-net poll and a picture announce as the same copy. Header-only, no
# platform code, so a Windows runner checks the same table as Linux.
add_executable(molink-core-copy-claim-test
  tests/copy_claim_test.cpp
)
target_include_directories(molink-core-copy-claim-test PRIVATE src)
set_target_properties(molink-core-copy-claim-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
add_test(NAME copy_claim COMMAND molink-core-copy-claim-test)

# One host file list is announced once, and copying the same files again is a
# new copy: the rules the clipboard watcher, the poll and the host's own write
# share. Header-only, so a Windows runner checks the same table as Linux.
add_executable(molink-core-files-claim-test
  tests/files_claim_test.cpp
)
target_include_directories(molink-core-files-claim-test PRIVATE src)
set_target_properties(molink-core-files-claim-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
add_test(NAME files_claim COMMAND molink-core-files-claim-test)

# The host stats view behind /api/stats: window rates, drop ratio and the
# channel-set reduction. Pure arithmetic over the pipeline window, so it runs
# wherever the core builds.
add_executable(molink-core-host-stats-test
  tests/host_stats_test.cpp
  src/stats/host_stats.cpp
  src/capture/pipeline_stats.cpp
)
target_include_directories(molink-core-host-stats-test PRIVATE src)
set_target_properties(molink-core-host-stats-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
add_test(NAME host_stats COMMAND molink-core-host-stats-test)

# Per-session drop trend behind /api/stats: ten-second window pruning and the
# frames-per-minute arithmetic. Pure data, no registry and no clock.
add_executable(molink-core-drop-rate-test
  tests/drop_rate_test.cpp
  src/stats/drop_rate.cpp
)
target_include_directories(molink-core-drop-rate-test PRIVATE src)
set_target_properties(molink-core-drop-rate-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
add_test(NAME drop_rate COMMAND molink-core-drop-rate-test)

# Per-session wire bitrate: two-second folding, staleness, and the thread-safe
# wrapper. Pure data, no registry and no clock.
add_executable(molink-core-stream-rate-test
  tests/stream_rate_test.cpp
  src/stats/stream_rate.cpp
)
target_include_directories(molink-core-stream-rate-test PRIVATE src)
set_target_properties(molink-core-stream-rate-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
add_test(NAME stream_rate COMMAND molink-core-stream-rate-test)

# Telegram access-request alerts: configuration rules, message/payload text,
# Bot API answer parsing and the exactly-once tracker. No socket is opened, so
# one fake environment drives every case. <nlohmann/json.hpp> arrives with the
# uvcpp package, which is why this lives under the core build.
if(MOLINK_BUILD_CORE)
add_executable(molink-core-telegram-test
  tests/telegram_test.cpp
  src/notify/telegram_rules.cpp
  src/notify/session_events.cpp
  src/notify/telegram_store.cpp
)
target_include_directories(molink-core-telegram-test PRIVATE src)
if(UVP_UVCPP_TARGET AND TARGET ${UVP_UVCPP_TARGET})
  get_target_property(_tg_inc ${UVP_UVCPP_TARGET} INTERFACE_INCLUDE_DIRECTORIES)
  if(_tg_inc)
    target_include_directories(molink-core-telegram-test PRIVATE ${_tg_inc})
  endif()
endif()
set_target_properties(molink-core-telegram-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
add_test(NAME telegram COMMAND molink-core-telegram-test)
endif()  # MOLINK_BUILD_CORE

# Host -> viewer clipboard file ranges: id/order validation, "the clipboard
# changed" (status 2), chunk bounds and short-read handling. Platform-neutral;
# the caller supplies the list that would have come from CF_HDROP.
add_executable(molink-core-clipboard-pull-test
  tests/clipboard_pull_test.cpp
  src/clipboard_pull.cpp
)
target_include_directories(molink-core-clipboard-pull-test PRIVATE src)
set_target_properties(molink-core-clipboard-pull-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
add_test(NAME clipboard_pull COMMAND molink-core-clipboard-pull-test)

# CF_HDROP enumeration -> clipboard_file list. The Windows drag-and-drop API
# itself is not portable; the mapping, invalid-entry handling and the
# "session layer owns the caps" rule are.
add_executable(molink-core-clipboard-files-test
  tests/clipboard_files_test.cpp
  src/clipboard/clipboard_files.cpp
)
target_include_directories(molink-core-clipboard-files-test PRIVATE src)
set_target_properties(molink-core-clipboard-files-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
add_test(NAME clipboard_files COMMAND molink-core-clipboard-files-test)

# CF_HTML framing behind the Windows "HTML Format" clipboard slot: fixed-width
# offsets, fragment slicing for padded/unpadded/Chrome-shaped blocks and the
# fallbacks for impossible offsets. Pure string logic, so every OS runs it and
# the Windows clipboard backend is not the only thing that ever sees a block.
add_executable(molink-core-cf-html-test
  tests/cf_html_test.cpp
  src/clipboard/cf_html.cpp
)
target_include_directories(molink-core-cf-html-test PRIVATE src)
set_target_properties(molink-core-cf-html-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
add_test(NAME cf_html COMMAND molink-core-cf-html-test)

# Virtual clipboard lifecycle: offer caps and naming, mount/unmount on a new
# announcement, bridge relay and the read-failure path. The FUSE layer itself
# is not linked; the test supplies a fake mount factory.
add_executable(molink-core-clipboard-virtual-test
  tests/clipboard_virtual_test.cpp
  src/clipboard_virtual.cpp
  src/clipboard_stage.cpp
)
target_include_directories(molink-core-clipboard-virtual-test PRIVATE src)
set_target_properties(molink-core-clipboard-virtual-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
add_test(NAME clipboard_virtual COMMAND molink-core-clipboard-virtual-test)

# The viewer-side IStream rules behind a virtual offer: 256 KiB range cap,
# EOF/short-read handling, seek arithmetic and failure propagation. COM is not
# involved, so this runs on every platform, including the Windows data object's
# byte accounting on Linux CI.
add_executable(molink-core-virtual-file-stream-test
  tests/virtual_file_stream_test.cpp
  src/clipboard/virtual_file_stream.cpp
)
target_include_directories(molink-core-virtual-file-stream-test PRIVATE src)
set_target_properties(molink-core-virtual-file-stream-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
add_test(NAME virtual_file_stream
  COMMAND molink-core-virtual-file-stream-test)

# Delayed clipboard rendering state machine: offer limits, per-session clear,
# and the 15 s / 10 s render budget. Platform-neutral, so Windows-only delayed
# rendering is still covered by the Linux CI build.
add_executable(molink-core-clipboard-lazy-test
  tests/clipboard_lazy_test.cpp
  src/clipboard_lazy.cpp
)
target_include_directories(molink-core-clipboard-lazy-test PRIVATE src)
set_target_properties(molink-core-clipboard-lazy-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
add_test(NAME clipboard_lazy COMMAND molink-core-clipboard-lazy-test)

# Windows-only: takes the OLE clipboard, then reads it back as Explorer does
# (FileGroupDescriptorW + FileContents IStream). It is skipped unless
# MOLINK_CLIPBOARD_WINDOWS_TEST=1 because it replaces the developer's clipboard.
# The fetch table behind it is covered by clipboard_lazy_test on every OS.
# X11 file clipboard writer: takes CLIPBOARD and asks the selection for
# text/uri-list and x-special/gnome-copied-files the way a file manager does.
# It replaces the developer's clipboard, so it is gated on an environment
# variable just like the Windows test.
if(MOLINK_HAVE_X11)
  add_executable(molink-core-x11-clipboard-files-test
    tests/x11_clipboard_files_test.cpp
    src/clipboard/x11_clipboard.cpp
    src/clipboard/clipboard_files.cpp
    src/clipboard/clipboard_image.cpp
    src/clipboard/clipboard_route.cpp
    src/diag_log.cpp
    src/util.cpp
    # The X11 clipboard registers its connection with the crash report
    # (platform/x11_ledger.h), so the POSIX crash backend has to be linked.
    src/platform/crash_dump_posix.cpp
  )
  molink_link_endpoint_text(molink-core-x11-clipboard-files-test)
  target_include_directories(molink-core-x11-clipboard-files-test PRIVATE src)
  target_compile_definitions(molink-core-x11-clipboard-files-test
    PRIVATE MOLINK_HAVE_X11=1)
  target_link_libraries(molink-core-x11-clipboard-files-test PRIVATE
    X11::X11 pthread)
  set_target_properties(molink-core-x11-clipboard-files-test PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
  add_test(NAME x11_clipboard_files
    COMMAND molink-core-x11-clipboard-files-test)
  # All three X11 selection tests own the same CLIPBOARD, so `ctest -j` must
  # not run them at the same time; the lock serializes exactly this group.
  set_tests_properties(x11_clipboard_files PROPERTIES
    SKIP_RETURN_CODE 77
    RESOURCE_LOCK x11_clipboard)

  # X11 PRIMARY: a viewer's text has to be pasteable with a middle click on
  # the host, and a local selection must not keep the old remote text alive.
  # Same environment gate as the file clipboard test, since it takes over the
  # developer's selections too.
  add_executable(molink-core-x11-clipboard-primary-test
    tests/x11_clipboard_primary_test.cpp
    src/clipboard/x11_clipboard.cpp
    src/clipboard/clipboard_files.cpp
    src/clipboard/clipboard_image.cpp
    src/clipboard/clipboard_route.cpp
    src/diag_log.cpp
    src/util.cpp
    src/platform/crash_dump_posix.cpp
  )
  molink_link_endpoint_text(molink-core-x11-clipboard-primary-test)
  target_include_directories(molink-core-x11-clipboard-primary-test PRIVATE src)
  target_compile_definitions(molink-core-x11-clipboard-primary-test
    PRIVATE MOLINK_HAVE_X11=1)
  target_link_libraries(molink-core-x11-clipboard-primary-test PRIVATE
    X11::X11 pthread)
  set_target_properties(molink-core-x11-clipboard-primary-test PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
  add_test(NAME x11_clipboard_primary
    COMMAND molink-core-x11-clipboard-primary-test)
  set_tests_properties(x11_clipboard_primary PROPERTIES
    SKIP_RETURN_CODE 77
    RESOURCE_LOCK x11_clipboard)

  # X11 rich text: `text/html` next to UTF8_STRING, both when the host
  # publishes a formatted copy and when it reads one from another application.
  # Same environment gate as the other selection tests.
  add_executable(molink-core-x11-clipboard-rich-text-test
    tests/x11_clipboard_rich_text_test.cpp
    src/clipboard/x11_clipboard.cpp
    src/clipboard/clipboard_files.cpp
    src/clipboard/clipboard_image.cpp
    src/clipboard/clipboard_route.cpp
    src/diag_log.cpp
    src/util.cpp
    src/platform/crash_dump_posix.cpp
  )
  molink_link_endpoint_text(molink-core-x11-clipboard-rich-text-test)
  target_include_directories(molink-core-x11-clipboard-rich-text-test
    PRIVATE src)
  target_compile_definitions(molink-core-x11-clipboard-rich-text-test
    PRIVATE MOLINK_HAVE_X11=1)
  target_link_libraries(molink-core-x11-clipboard-rich-text-test PRIVATE
    X11::X11 pthread)
  set_target_properties(molink-core-x11-clipboard-rich-text-test PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
  add_test(NAME x11_clipboard_rich_text
    COMMAND molink-core-x11-clipboard-rich-text-test)
  set_tests_properties(x11_clipboard_rich_text PROPERTIES
    SKIP_RETURN_CODE 77
    RESOURCE_LOCK x11_clipboard)
endif()

# macOS clipboard runtime: NSPasteboard text, PNG image and the `public.html`
# rich-text flavour round-trip through the same service the host builds. The
# core build proves the backend compiles; this is the only place it actually
# talks to a pasteboard, and the raw AppKit read proves a foreign application
# sees the html slot the host wrote. Gated on an environment variable because
# it replaces the clipboard, and only linked on macOS because NSPasteboard is
# the point.
if(APPLE)
  add_executable(molink-core-macos-clipboard-test
    tests/macos_clipboard_test.mm
    src/clipboard/macos_clipboard.mm
    src/clipboard/clipboard_image.cpp
    src/clipboard/cf_html.cpp
  )
  target_include_directories(molink-core-macos-clipboard-test PRIVATE src)
  target_link_libraries(molink-core-macos-clipboard-test PRIVATE
    "-framework AppKit" "-framework Foundation")
  set_target_properties(molink-core-macos-clipboard-test PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
  add_test(NAME macos_clipboard
    COMMAND molink-core-macos-clipboard-test)
  set_tests_properties(macos_clipboard PROPERTIES
    SKIP_RETURN_CODE 77)
endif()

# macOS cursor runtime: NSCursor -> cursor_snapshot through the same code the
# capture loop uses. The core build only proves it compiles; this reads the
# real system cursor. A headless runner has no cursor image, which the test
# reports as a skip so the job does not turn an environment fact into a red
# build.
if(APPLE)
  add_executable(molink-core-macos-cursor-test
    tests/macos_cursor_test.cpp
    src/capture/macos_cursor.mm
    src/capture/cursor_pixels.cpp
  )
  target_include_directories(molink-core-macos-cursor-test PRIVATE src)
  target_link_libraries(molink-core-macos-cursor-test PRIVATE
    "-framework AppKit" "-framework Foundation" "-framework CoreGraphics")
  set_target_properties(molink-core-macos-cursor-test PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
  add_test(NAME macos_cursor COMMAND molink-core-macos-cursor-test)
  set_tests_properties(macos_cursor PROPERTIES
    SKIP_RETURN_CODE 77)
endif()

if(WIN32)
  add_executable(molink-core-windows-clipboard-stream-test
    tests/windows_clipboard_stream_test.cpp
    src/clipboard/windows_clipboard.cpp
    src/clipboard/cf_html.cpp
    src/clipboard/windows_data_object.cpp
    src/clipboard/windows_virtual_clipboard.cpp
    src/clipboard/virtual_file_stream.cpp
    src/clipboard/clipboard_files.cpp
    src/clipboard/clipboard_image.cpp
    src/clipboard/clipboard_image_win.cpp
    src/diag_log.cpp
    src/util.cpp
    src/clipboard_lazy.cpp
  )
  molink_link_endpoint_text(molink-core-windows-clipboard-stream-test)
  target_include_directories(molink-core-windows-clipboard-stream-test
    PRIVATE src)
  target_link_libraries(molink-core-windows-clipboard-stream-test
    PRIVATE ole32 oleaut32 uuid shell32 user32 gdi32 windowscodecs
            ws2_32 iphlpapi)
  set_target_properties(molink-core-windows-clipboard-stream-test PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
  add_test(NAME windows_clipboard_stream
    COMMAND molink-core-windows-clipboard-stream-test)
  set_tests_properties(windows_clipboard_stream PROPERTIES
    SKIP_RETURN_CODE 77 RESOURCE_LOCK windows_real_clipboard)

  # Rich text through the real clipboard: the backend publishes text + html,
  # then the raw `HTML Format` slot is re-parsed and hand-sliced the way Word or
  # Chrome does on paste. Same env gate as the stream test (it replaces the
  # developer's clipboard), and the same lock: both own the one clipboard.
  add_executable(molink-core-windows-clipboard-rich-text-test
    tests/windows_clipboard_rich_text_test.cpp
    src/clipboard/windows_clipboard.cpp
    src/clipboard/cf_html.cpp
    src/clipboard/windows_data_object.cpp
    src/clipboard/windows_virtual_clipboard.cpp
    src/clipboard/virtual_file_stream.cpp
    src/clipboard/clipboard_files.cpp
    src/clipboard/clipboard_image.cpp
    src/clipboard/clipboard_image_win.cpp
    src/diag_log.cpp
    src/util.cpp
    src/clipboard_lazy.cpp
  )
  molink_link_endpoint_text(molink-core-windows-clipboard-rich-text-test)
  target_include_directories(molink-core-windows-clipboard-rich-text-test
    PRIVATE src)
  target_link_libraries(molink-core-windows-clipboard-rich-text-test
    PRIVATE ole32 oleaut32 uuid shell32 user32 gdi32 windowscodecs
            ws2_32 iphlpapi)
  set_target_properties(molink-core-windows-clipboard-rich-text-test PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
  add_test(NAME windows_clipboard_rich_text
    COMMAND molink-core-windows-clipboard-rich-text-test)
  set_tests_properties(windows_clipboard_rich_text PROPERTIES
    SKIP_RETURN_CODE 77 RESOURCE_LOCK windows_real_clipboard)

  # CF_DIB <-> PNG behind the image clipboard. WIC is a system component, and
  # this test never opens the real clipboard, so it runs unconditionally.
  add_executable(molink-core-windows-clipboard-image-test
    tests/windows_clipboard_image_test.cpp
    src/clipboard/clipboard_image.cpp
    src/clipboard/clipboard_image_win.cpp
  )
  target_include_directories(molink-core-windows-clipboard-image-test
    PRIVATE src)
  target_link_libraries(molink-core-windows-clipboard-image-test
    PRIVATE ole32 uuid windowscodecs)
  set_target_properties(molink-core-windows-clipboard-image-test PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
  add_test(NAME windows_clipboard_image
    COMMAND molink-core-windows-clipboard-image-test)

  # Reads a fake IDataObject exactly the way the host reads mstsc's nested-RDP
  # offer: FileGroupDescriptorW first, FileContents streams second, and
  # CF_HDROP only when the stream formats are absent. It never touches the
  # real clipboard, so it runs unconditionally on Windows.
  add_executable(molink-core-windows-data-object-test
    tests/windows_data_object_test.cpp
    src/clipboard/windows_data_object.cpp
  )
  target_include_directories(molink-core-windows-data-object-test PRIVATE src)
  target_link_libraries(molink-core-windows-data-object-test
    PRIVATE ole32 oleaut32 uuid)
  set_target_properties(molink-core-windows-data-object-test PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
  add_test(NAME windows_data_object
    COMMAND molink-core-windows-data-object-test)

  # The viewer-side counterpart: the data object that publishes a remote
  # clipboard selection as FileContents streams. It never touches the real
  # clipboard, so it runs unconditionally on Windows.
  add_executable(molink-core-windows-virtual-object-test
    tests/windows_virtual_clipboard_test.cpp
    src/clipboard/windows_virtual_clipboard.cpp
    src/clipboard/windows_data_object.cpp
    src/clipboard/virtual_file_stream.cpp
  )
  target_include_directories(molink-core-windows-virtual-object-test
    PRIVATE src)
  target_link_libraries(molink-core-windows-virtual-object-test
    PRIVATE ole32 oleaut32 uuid shell32 user32)
  set_target_properties(molink-core-windows-virtual-object-test PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
  add_test(NAME windows_virtual_object
    COMMAND molink-core-windows-virtual-object-test)

  # The same offer through the real clipboard: STA thread, message loop,
  # OleSetClipboard and a read back via OleGetClipboard. Gated because it
  # replaces the developer's clipboard.
  add_executable(molink-core-windows-virtual-install-test
    tests/windows_virtual_clipboard_install_test.cpp
    src/clipboard/windows_virtual_clipboard.cpp
    src/clipboard/windows_data_object.cpp
    src/clipboard/virtual_file_stream.cpp
  )
  target_include_directories(molink-core-windows-virtual-install-test
    PRIVATE src)
  target_link_libraries(molink-core-windows-virtual-install-test
    PRIVATE ole32 oleaut32 uuid shell32 user32)
  set_target_properties(molink-core-windows-virtual-install-test PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
  add_test(NAME windows_virtual_install
    COMMAND molink-core-windows-virtual-install-test)
  set_tests_properties(windows_virtual_install PROPERTIES
    SKIP_RETURN_CODE 77)
endif()

add_executable(molink-core-tile-scale-test
  tests/tile_scale_test.cpp
)
target_include_directories(molink-core-tile-scale-test PRIVATE src)
set_target_properties(molink-core-tile-scale-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
add_test(NAME tile_scale COMMAND molink-core-tile-scale-test)

# RFC 6238 vectors and the sealed-at-rest secret: pure crypto, no libuvcpp.
add_executable(molink-core-totp-test
  tests/totp_test.cpp
  src/totp.cpp
)
target_include_directories(molink-core-totp-test PRIVATE src)
if(WIN32)
  # totp.cpp reads the kernel entropy source (BCryptGenRandom).
  target_link_libraries(molink-core-totp-test PRIVATE bcrypt)
endif()
set_target_properties(molink-core-totp-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
add_test(NAME totp COMMAND molink-core-totp-test)

# The capability presets are pure data, so the refusal matrix is checked
# without a transport.
add_executable(molink-core-capability-test
  tests/capability_test.cpp
)
target_include_directories(molink-core-capability-test PRIVATE src)
set_target_properties(molink-core-capability-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
add_test(NAME capability COMMAND molink-core-capability-test)

# Hello capability negotiation: the nested `capabilities` object, the flat
# spellings older clients send, and the precedence between them. The reader is
# pure JSON handling; it needs the libuvcpp header, so the MOLINK_BUILD_CORE=OFF
# protocol job (no libuvcpp) skips it like the other JSON tests.
if(UVP_UVCPP_PREFIX)
add_executable(molink-core-viewer-capabilities-test
  tests/viewer_capabilities_test.cpp
  src/viewer_capabilities.cpp
)
target_include_directories(molink-core-viewer-capabilities-test PRIVATE
  src ${UVP_UVCPP_PREFIX}/include)
set_target_properties(molink-core-viewer-capabilities-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
add_test(NAME viewer_capabilities COMMAND molink-core-viewer-capabilities-test)
endif()

# Connection budgets and per-session capability overrides. The fake transport
# keeps this independent of libuvcpp and of the socket libraries.
add_executable(molink-core-session-registry-test
  tests/session_registry_test.cpp
  src/session_registry.cpp
  src/stats/drop_rate.cpp
  src/stats/stream_rate.cpp
  src/util.cpp
)
molink_link_endpoint_text(molink-core-session-registry-test)
target_include_directories(molink-core-session-registry-test PRIVATE src)
set_target_properties(molink-core-session-registry-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
add_test(NAME session_registry COMMAND molink-core-session-registry-test)

# Session purpose gates capture and input. Pure header, no transport.
add_executable(molink-core-session-intent-test
  tests/session_intent_test.cpp
)
target_include_directories(molink-core-session-intent-test PRIVATE src)
set_target_properties(molink-core-session-intent-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
add_test(NAME session_intent COMMAND molink-core-session-intent-test)

# The tile <-> AV1 stream hand-over is pure state machine.
add_executable(molink-core-stream-policy-test
  tests/stream_policy_test.cpp
)
target_include_directories(molink-core-stream-policy-test PRIVATE src)
set_target_properties(molink-core-stream-policy-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
add_test(NAME stream_policy COMMAND molink-core-stream-policy-test)

# Multi-encoder routing: the union of the viewers' decoders with coverage.
add_executable(molink-core-stream-routing-test
  tests/stream_routing_test.cpp
)
target_include_directories(molink-core-stream-routing-test PRIVATE src)
set_target_properties(molink-core-stream-routing-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
add_test(NAME stream_routing COMMAND molink-core-stream-routing-test)

# Video path selection: auto / tiles / stream, and what the welcome offers.
add_executable(molink-core-video-mode-test
  tests/video_mode_test.cpp
)
target_include_directories(molink-core-video-mode-test PRIVATE src)
set_target_properties(molink-core-video-mode-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
add_test(NAME video_mode COMMAND molink-core-video-mode-test)

# Viewer-owned picture presets: validation, plan defaults and the
# "rebuild forces a keyframe" contract.
add_executable(molink-core-session-preset-test
  tests/session_preset_test.cpp
  src/session_preset.cpp
  src/capture/quality_profile.cpp
)
target_include_directories(molink-core-session-preset-test PRIVATE src)
target_compile_definitions(molink-core-session-preset-test PRIVATE
  MOLINK_SESSION_PRESET_TEST=1)
set_target_properties(molink-core-session-preset-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
add_test(NAME session_preset COMMAND molink-core-session-preset-test)

# The native shell's session-preset payload is built by a Windows-independent
# source, so the exact bytes the viewer puts on the wire are tested here on
# Linux (and in the Windows protocol job) without a display or Win32.
add_executable(molink-core-preset-message-test
  tests/preset_message_test.cpp
  "${CMAKE_CURRENT_SOURCE_DIR}/../shell/windows/preset_message.cpp"
)
target_include_directories(molink-core-preset-message-test PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/../shell/windows")
if(MSVC)
  # The tier labels and the expected JSON are UTF-8 source text.
  target_compile_options(molink-core-preset-message-test PRIVATE /utf-8)
endif()
set_target_properties(molink-core-preset-message-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
add_test(NAME preset_message COMMAND molink-core-preset-message-test)

# The native shell's preset debounce/de-dup, applied-receipt merge and
# per-host storage rules are header-only so Linux exercises the same code.
add_executable(molink-core-native-preset-state-test
  tests/native_preset_state_test.cpp
  "${CMAKE_CURRENT_SOURCE_DIR}/../shell/windows/preset_message.cpp"
)
target_include_directories(molink-core-native-preset-state-test PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/../shell/windows")
if(MSVC)
  target_compile_options(molink-core-native-preset-state-test PRIVATE /utf-8)
endif()
set_target_properties(molink-core-native-preset-state-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
add_test(NAME native_preset_state
  COMMAND molink-core-native-preset-state-test)

# The native shell's string table: every key must carry both languages, and
# the language preference document the shell reads at startup round-trips.
# No Win32: the same source is compiled into the Windows client.
add_executable(molink-core-ui-strings-test
  tests/ui_strings_test.cpp
  "${CMAKE_CURRENT_SOURCE_DIR}/../shell/windows/ui_strings.cpp"
)
target_include_directories(molink-core-ui-strings-test PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/../shell/windows")
if(MSVC)
  # The table carries UTF-8 Chinese source text.
  target_compile_options(molink-core-ui-strings-test PRIVATE /utf-8)
endif()
set_target_properties(molink-core-ui-strings-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
add_test(NAME ui_strings COMMAND molink-core-ui-strings-test)

# Tray / autostart rules shared by the three desktop shells: the Windows Run
# value format and match, the Linux .desktop entry and its enabled check, the
# close_to_tray default, and the log line. Header-only, so the shells and this
# test compile the exact same code. No Win32 or GTK.
add_executable(molink-core-tray-settings-test
  tests/tray_settings_test.cpp)
target_include_directories(molink-core-tray-settings-test PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/../shell/common")
set_target_properties(molink-core-tray-settings-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
foreach(uvp_config ${CMAKE_CONFIGURATION_TYPES})
  string(TOUPPER "${uvp_config}" uvp_config_upper)
  set_target_properties(molink-core-tray-settings-test PROPERTIES
    "RUNTIME_OUTPUT_DIRECTORY_${uvp_config_upper}" "${CMAKE_BINARY_DIR}")
endforeach()
add_test(NAME tray_settings COMMAND molink-core-tray-settings-test)

# Watermark proximity geometry and the 28 px / 80 ms fade rules, shared with
# the Windows painter so they can be checked without a display.
add_executable(molink-core-watermark-fade-test
  tests/watermark_fade_test.cpp
  "${CMAKE_CURRENT_SOURCE_DIR}/../shell/windows/watermark_fade.cpp"
)
target_include_directories(molink-core-watermark-fade-test PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/../shell/windows")
set_target_properties(molink-core-watermark-fade-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
add_test(NAME watermark_fade COMMAND molink-core-watermark-fade-test)

# Clipboard text sync without Win32: the empty/duplicate/192 KiB rules and the
# echo table (two-minute window, 64 entries) are shared with the native shell
# and tested here on Linux. The Windows calls themselves stay in ui_kit_demo.
add_executable(molink-core-clipboard-sync-test
  tests/clipboard_sync_test.cpp
  "${CMAKE_CURRENT_SOURCE_DIR}/../shell/windows/clipboard_sync.cpp"
)
target_include_directories(molink-core-clipboard-sync-test PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/../shell/windows")
set_target_properties(molink-core-clipboard-sync-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
add_test(NAME clipboard_sync COMMAND molink-core-clipboard-sync-test)

# Clipboard outbound rules without Win32: the poll gate (interval + sequence
# dedupe, stop on disconnect), the eager fallback decision (256 MiB per-file
# and total caps) and the clipboard-files card model are shared with the
# native shell and tested here on Linux.
add_executable(molink-core-clipboard-out-test
  tests/clipboard_out_test.cpp
  "${CMAKE_CURRENT_SOURCE_DIR}/../shell/windows/clipboard_out.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/../shell/windows/clipboard_files.cpp"
)
target_include_directories(molink-core-clipboard-out-test PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/../shell/windows")
set_target_properties(molink-core-clipboard-out-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
add_test(NAME clipboard_out COMMAND molink-core-clipboard-out-test)

# Clipboard coexistence: who owns the clipboard, which viewer is active, and
# the per-session echo table (so two connected viewers cannot suppress each
# other's genuine copies). Pure data; the platform owner calls live in the
# X11/Windows/macOS backends.
add_executable(molink-core-clipboard-route-test
  tests/clipboard_route_test.cpp
  src/clipboard/clipboard_route.cpp
  src/util.cpp
)
molink_link_endpoint_text(molink-core-clipboard-route-test)
target_include_directories(molink-core-clipboard-route-test PRIVATE src)
set_target_properties(molink-core-clipboard-route-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
foreach(uvp_config ${CMAKE_CONFIGURATION_TYPES})
  string(TOUPPER "${uvp_config}" uvp_config_upper)
  set_target_properties(molink-core-clipboard-route-test PROPERTIES
    "RUNTIME_OUTPUT_DIRECTORY_${uvp_config_upper}" "${CMAKE_BINARY_DIR}")
endforeach()
add_test(NAME clipboard_route COMMAND molink-core-clipboard-route-test)

# Clipboard image rules: the 8 MiB compressed cap, the de-duplication hash and
# the owner decision that keeps a self-written image from being announced as a
# fresh local copy. Pure data; platform conversions live in their own tests.
add_executable(molink-core-clipboard-image-test
  tests/clipboard_image_test.cpp
  src/clipboard/clipboard_image.cpp
)
target_include_directories(molink-core-clipboard-image-test PRIVATE src)
set_target_properties(molink-core-clipboard-image-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
add_test(NAME clipboard_image COMMAND molink-core-clipboard-image-test)

# Clipboard *files* without Win32: the 8 / 1 TiB / 4 TiB pull caps and
# omitted count, the 256 KiB range boundaries, the staging path, the retry
# budget and the echo table are shared with the native shell and tested here.
add_executable(molink-core-native-clipboard-files-test
  tests/native_clipboard_files_test.cpp
  "${CMAKE_CURRENT_SOURCE_DIR}/../shell/windows/clipboard_files.cpp"
)
target_include_directories(molink-core-native-clipboard-files-test PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/../shell/windows")
set_target_properties(molink-core-native-clipboard-files-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
add_test(NAME native_clipboard_files
         COMMAND molink-core-native-clipboard-files-test)

# File-panel rules without Win32: the path grammar (typing C:\Windows, ~,
# relative paths, drive/UNC crumbs), the Ctrl/Shift selection model and the
# per-task aggregation are shared with the native shell and tested here.
add_executable(molink-core-file-panel-logic-test
  tests/file_panel_logic_test.cpp
  "${CMAKE_CURRENT_SOURCE_DIR}/../shell/windows/file_panel_logic.cpp"
)
target_include_directories(molink-core-file-panel-logic-test PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/../shell/windows")
set_target_properties(molink-core-file-panel-logic-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
add_test(NAME file_panel_logic COMMAND molink-core-file-panel-logic-test)

# Dual-pane file panel rules: wide/stacked/collapsed layout, per-pane
# path/selection independence, navigation history and upload/download gates.
# Header-only and Win32-free, so the Windows shell and this test share it.
add_executable(molink-core-native-file-panel-state-test
  tests/native_file_panel_state_test.cpp
  "${CMAKE_CURRENT_SOURCE_DIR}/../shell/windows/file_panel_logic.cpp"
)
target_include_directories(molink-core-native-file-panel-state-test PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/../shell/windows")
set_target_properties(molink-core-native-file-panel-state-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
add_test(NAME native_file_panel_state
         COMMAND molink-core-native-file-panel-state-test)

# Keyboard translation and the pressed-key state machine without Win32: the
# keypad/NumLock mapping, duplicate key-down filtering, blur release and the
# shortcut injection order are shared with the native shell and tested here.
add_executable(molink-core-input-state-test
  tests/input_state_test.cpp
  "${CMAKE_CURRENT_SOURCE_DIR}/../shell/windows/input_state.cpp"
)
target_include_directories(molink-core-input-state-test PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/../shell/windows")
set_target_properties(molink-core-input-state-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
add_test(NAME input_state COMMAND molink-core-input-state-test)

# Automatic quality: the tier ladder, hysteresis/dwell and the load-aware
# frame rate are pure and shared with the native shell, so the thresholds the
# Web uses can be pinned on Linux.
add_executable(molink-core-adaptive-quality-test
  tests/adaptive_quality_test.cpp
  "${CMAKE_CURRENT_SOURCE_DIR}/../shell/windows/adaptive_quality.cpp"
)
target_include_directories(molink-core-adaptive-quality-test PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/../shell/windows")
set_target_properties(molink-core-adaptive-quality-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
add_test(NAME adaptive_quality COMMAND molink-core-adaptive-quality-test)

# Multi-monitor selection: welcome.displays parsing and the "a real switch
# resets the decoder" rule are shared with the native shell.
add_executable(molink-core-display-selector-test
  tests/display_selector_test.cpp
  "${CMAKE_CURRENT_SOURCE_DIR}/../shell/windows/display_selector.cpp"
)
target_include_directories(molink-core-display-selector-test PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/../shell/windows")
if(MSVC)
  # The parsed UTF-8 monitor name is source text in the test.
  target_compile_options(molink-core-display-selector-test PRIVATE /utf-8)
endif()
set_target_properties(molink-core-display-selector-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
add_test(NAME display_selector COMMAND molink-core-display-selector-test)

# Wayland portal helpers: pointer/button/keycode mappings are pure so the
# correctness of the D-Bus-facing code can be pinned without a compositor.
add_executable(molink-core-wayland-math-test
  tests/wayland_math_test.cpp
)
target_include_directories(molink-core-wayland-math-test PRIVATE src)
set_target_properties(molink-core-wayland-math-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
add_test(NAME wayland_math COMMAND molink-core-wayland-math-test)

# Multi-monitor hotplug/resize/rotate: the layout comparison and the primary
# selection are pure, so fake lists drive each case without a display server.
add_executable(molink-core-display-layout-test
  tests/display_layout_test.cpp
)
target_include_directories(molink-core-display-layout-test PRIVATE src)
set_target_properties(molink-core-display-layout-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
foreach(uvp_config ${CMAKE_CONFIGURATION_TYPES})
  string(TOUPPER ${uvp_config} uvp_config_upper)
  set_target_properties(molink-core-display-layout-test PROPERTIES
    "RUNTIME_OUTPUT_DIRECTORY_${uvp_config_upper}" "${CMAKE_BINARY_DIR}")
endforeach()
add_test(NAME display_layout COMMAND molink-core-display-layout-test)

# The pinned-certificate cache: content-addressed name, reuse, refresh after a
# damaged entry, and the write itself. The last part is the point of the test:
# every store goes through the shared private-file writer, so the PEM lands
# owner-only, atomically, and never through a symlink planted at the
# predictable cache name.
if(MOLINK_BUILD_CORE AND UNIX AND OpenSSL_FOUND)
  add_executable(molink-core-tls-pin-cache-test
    tests/tls_pin_cache_test.cpp
    src/transport/tls_pin.cpp
  )
  target_include_directories(molink-core-tls-pin-cache-test PRIVATE src)
  target_compile_definitions(molink-core-tls-pin-cache-test PRIVATE
    MOLINK_HAVE_OPENSSL=1)
  target_link_libraries(molink-core-tls-pin-cache-test PRIVATE
    OpenSSL::SSL OpenSSL::Crypto)
  set_target_properties(molink-core-tls-pin-cache-test PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
  foreach(uvp_config ${CMAKE_CONFIGURATION_TYPES})
    string(TOUPPER ${uvp_config} uvp_config_upper)
    set_target_properties(molink-core-tls-pin-cache-test PROPERTIES
      "RUNTIME_OUTPUT_DIRECTORY_${uvp_config_upper}" "${CMAKE_BINARY_DIR}")
  endforeach()
  add_test(NAME tls_pin_cache COMMAND molink-core-tls-pin-cache-test)
endif()

# The WebTransport identity: the browser pins this certificate by hash and
# still checks the name, so the generated SAN list and its rotation are
# asserted here instead of only in a browser.
if(UNIX AND OpenSSL_FOUND)
  add_executable(molink-core-tls-identity-test
    tests/tls_identity_test.cpp
    src/tls_identity.cpp
  )
  target_include_directories(molink-core-tls-identity-test PRIVATE src)
  target_compile_definitions(molink-core-tls-identity-test PRIVATE
    MOLINK_HAVE_OPENSSL=1)
  target_link_libraries(molink-core-tls-identity-test PRIVATE
    OpenSSL::SSL OpenSSL::Crypto)
  set_target_properties(molink-core-tls-identity-test PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
  add_test(NAME tls_identity COMMAND molink-core-tls-identity-test)
endif()

# Per-OS home/cache/clipboard path policy: pure functions over an injected
# environment, so the Windows and macOS layouts are asserted on every CI host.
add_executable(molink-core-platform-paths-test
  tests/platform_paths_test.cpp
  src/platform/platform_executable.cpp
)
target_include_directories(molink-core-platform-paths-test PRIVATE src)
set_target_properties(molink-core-platform-paths-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
foreach(uvp_config ${CMAKE_CONFIGURATION_TYPES})
  string(TOUPPER ${uvp_config} uvp_config_upper)
  set_target_properties(molink-core-platform-paths-test PROPERTIES
    "RUNTIME_OUTPUT_DIRECTORY_${uvp_config_upper}" "${CMAKE_BINARY_DIR}")
endforeach()
add_test(NAME platform_paths COMMAND molink-core-platform-paths-test)

# Command-line parsing for the transport endpoints. `--webtransport-port` has
# to be movable: the browser accepts WebTransport only through a short-lived
# certificate on its own port, and another moLink product on the same machine
# cannot share it.
add_executable(molink-core-config-test
  tests/config_test.cpp
  src/config.cpp
  src/util.cpp
)
target_include_directories(molink-core-config-test PRIVATE src)
# util.cpp classifies peer addresses through net/endpoint.cpp, which needs
# Winsock on Windows (inet_pton). Going through the helper keeps this target
# from linking on Linux and failing on MSVC with LNK2019 __imp_inet_pton.
molink_link_endpoint_text(molink-core-config-test)
set_target_properties(molink-core-config-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
foreach(uvp_config ${CMAKE_CONFIGURATION_TYPES})
  string(TOUPPER ${uvp_config} uvp_config_upper)
  set_target_properties(molink-core-config-test PROPERTIES
    "RUNTIME_OUTPUT_DIRECTORY_${uvp_config_upper}" "${CMAKE_BINARY_DIR}")
endforeach()
add_test(NAME config COMMAND molink-core-config-test)

# UTC reading of broken-down time, shared by the diagnostic log and the
# directory client's `Retry-After` parser. Header-inline, so the target adds no
# source file; the assertions cover the epoch, a negative instant and the
# irrelevance of the DST flag.
add_executable(molink-core-platform-time-convert-test
  tests/platform_time_convert_test.cpp
)
target_include_directories(molink-core-platform-time-convert-test PRIVATE src)
set_target_properties(molink-core-platform-time-convert-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
foreach(uvp_config ${CMAKE_CONFIGURATION_TYPES})
  string(TOUPPER ${uvp_config} uvp_config_upper)
  set_target_properties(molink-core-platform-time-convert-test PROPERTIES
    "RUNTIME_OUTPUT_DIRECTORY_${uvp_config_upper}" "${CMAKE_BINARY_DIR}")
endforeach()
add_test(NAME platform_time_convert
  COMMAND molink-core-platform-time-convert-test)

# Startup session report: the pure X11/Wayland classification from the
# environment, the capture/input backend pair it implies, and the one-line
# warning the host shows for a Wayland session. Source-free on the host, so it
# runs on every CI platform.
add_executable(molink-core-platform-display-session-test
  tests/platform_display_session_test.cpp
  src/platform/display_session.cpp
)
target_include_directories(molink-core-platform-display-session-test
  PRIVATE src)
set_target_properties(molink-core-platform-display-session-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
foreach(uvp_config ${CMAKE_CONFIGURATION_TYPES})
  string(TOUPPER ${uvp_config} uvp_config_upper)
  set_target_properties(molink-core-platform-display-session-test PROPERTIES
    "RUNTIME_OUTPUT_DIRECTORY_${uvp_config_upper}" "${CMAKE_BINARY_DIR}")
endforeach()
add_test(NAME platform_display_session
  COMMAND molink-core-platform-display-session-test)

# Who owns the optional privilege helper: Windows starts and stops its
# LocalSystem service from the core, Linux leaves the systemd user unit to the
# user manager. The rule is pure, so the no-op half is asserted on every host;
# the Windows half compiles the real service calls in and links advapi32.
add_executable(molink-core-platform-session-helper-test
  tests/platform_session_helper_test.cpp
  src/platform/session_helper.cpp
  src/service_control.cpp
  src/platform/service_windows.cpp
  src/platform/service_linux.cpp
  src/platform/service_other.cpp
)
target_include_directories(molink-core-platform-session-helper-test
  PRIVATE src)
if(WIN32)
  target_link_libraries(molink-core-platform-session-helper-test PRIVATE
    advapi32 shell32 wtsapi32)
endif()
set_target_properties(molink-core-platform-session-helper-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
foreach(uvp_config ${CMAKE_CONFIGURATION_TYPES})
  string(TOUPPER ${uvp_config} uvp_config_upper)
  set_target_properties(molink-core-platform-session-helper-test PROPERTIES
    "RUNTIME_OUTPUT_DIRECTORY_${uvp_config_upper}" "${CMAKE_BINARY_DIR}")
endforeach()
add_test(NAME platform_session_helper
  COMMAND molink-core-platform-session-helper-test)

# Private file writes (settings, 2FA key, sessions, identity, UI prefs): the
# bytes must land exactly, an existing file must be replaced in one step, and
# the file must be owner-only afterwards. Runs on the host filesystem so each
# CI host checks its own rename/chmod behaviour.
add_executable(molink-core-private-file-test
  tests/private_file_test.cpp
)
target_include_directories(molink-core-private-file-test PRIVATE src)
set_target_properties(molink-core-private-file-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
foreach(uvp_config ${CMAKE_CONFIGURATION_TYPES})
  string(TOUPPER ${uvp_config} uvp_config_upper)
  set_target_properties(molink-core-private-file-test PROPERTIES
    "RUNTIME_OUTPUT_DIRECTORY_${uvp_config_upper}" "${CMAKE_BINARY_DIR}")
endforeach()
add_test(NAME private_file COMMAND molink-core-private-file-test)

# The system trust bundle and system error text the update client reads. Both
# are platform lookups now, so the test pins the environment rules here instead
# of trusting whichever CA layout the build host happens to have.
add_executable(molink-core-platform-trust-store-test
  tests/platform_trust_store_test.cpp
)
target_include_directories(molink-core-platform-trust-store-test PRIVATE src)
set_target_properties(molink-core-platform-trust-store-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
foreach(uvp_config ${CMAKE_CONFIGURATION_TYPES})
  string(TOUPPER ${uvp_config} uvp_config_upper)
  set_target_properties(molink-core-platform-trust-store-test PROPERTIES
    "RUNTIME_OUTPUT_DIRECTORY_${uvp_config_upper}" "${CMAKE_BINARY_DIR}")
endforeach()
add_test(NAME platform_trust_store COMMAND molink-core-platform-trust-store-test)

# The socket primitives shared by discovery, port forwarding and the peer
# probe, exercised on a real loopback connection so each CI host checks its own
# Winsock/POSIX mapping rather than a compile-time table.
add_executable(molink-core-platform-socket-test
  tests/platform_socket_test.cpp
)
target_include_directories(molink-core-platform-socket-test PRIVATE src)
if(WIN32)
  target_link_libraries(molink-core-platform-socket-test PRIVATE ws2_32)
endif()
set_target_properties(molink-core-platform-socket-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
foreach(uvp_config ${CMAKE_CONFIGURATION_TYPES})
  string(TOUPPER ${uvp_config} uvp_config_upper)
  set_target_properties(molink-core-platform-socket-test PROPERTIES
    "RUNTIME_OUTPUT_DIRECTORY_${uvp_config_upper}" "${CMAKE_BINARY_DIR}")
endforeach()
add_test(NAME platform_socket COMMAND molink-core-platform-socket-test)

# The kernel entropy path behind the 2FA secret: two fills never repeat, every
# byte value appears, and the lengths that cross a platform chunk boundary come
# back exact. The helper is header-inline, so the target needs no source file.
add_executable(molink-core-platform-secure-random-test
  tests/platform_secure_random_test.cpp
)
target_include_directories(molink-core-platform-secure-random-test PRIVATE src)
if(WIN32)
  target_link_libraries(molink-core-platform-secure-random-test PRIVATE bcrypt)
endif()
set_target_properties(molink-core-platform-secure-random-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
foreach(uvp_config ${CMAKE_CONFIGURATION_TYPES})
  string(TOUPPER ${uvp_config} uvp_config_upper)
  set_target_properties(molink-core-platform-secure-random-test PROPERTIES
    "RUNTIME_OUTPUT_DIRECTORY_${uvp_config_upper}" "${CMAKE_BINARY_DIR}")
endforeach()
add_test(NAME platform_secure_random
  COMMAND molink-core-platform-secure-random-test)

# The host/shell shared picture surface: create/unmap/delete the backing file
# and publish the frame sequence across a real process boundary. The writer and
# reader halves run in two processes on POSIX so the release-store rule is
# checked against a live second view, not against itself.
add_executable(molink-core-platform-shared-mapping-test
  tests/platform_shared_mapping_test.cpp
  src/platform/shared_mapping.cpp
)
target_include_directories(molink-core-platform-shared-mapping-test PRIVATE src)
set_target_properties(molink-core-platform-shared-mapping-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
foreach(uvp_config ${CMAKE_CONFIGURATION_TYPES})
  string(TOUPPER ${uvp_config} uvp_config_upper)
  set_target_properties(molink-core-platform-shared-mapping-test PROPERTIES
    "RUNTIME_OUTPUT_DIRECTORY_${uvp_config_upper}" "${CMAKE_BINARY_DIR}")
endforeach()
add_test(NAME platform_shared_mapping
         COMMAND molink-core-platform-shared-mapping-test)

# Host-process facts shared by the API and the startup summary: the pid, the
# LocalSystem session helper answer and the virtual-file clipboard ownership
# rule. Each host asserts its own side, so the Windows-only branches are built
# and run by windows-core instead of only compiled on Linux.
add_executable(molink-core-platform-host-test
  tests/platform_host_test.cpp
  src/platform/platform_host.cpp
)
target_include_directories(molink-core-platform-host-test PRIVATE src)
set_target_properties(molink-core-platform-host-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
foreach(uvp_config ${CMAKE_CONFIGURATION_TYPES})
  string(TOUPPER ${uvp_config} uvp_config_upper)
  set_target_properties(molink-core-platform-host-test PROPERTIES
    "RUNTIME_OUTPUT_DIRECTORY_${uvp_config_upper}" "${CMAKE_BINARY_DIR}")
endforeach()
add_test(NAME platform_host COMMAND molink-core-platform-host-test)

# Process preparation (console UTF-8, per-monitor DPI awareness). The shell and
# the core both start through it; the Windows half is asserted on a real host
# so it cannot rot into compile-only code.
add_executable(molink-core-process-prepare-test
  tests/process_prepare_test.cpp
  src/platform/platform_process.cpp
)
target_include_directories(molink-core-process-prepare-test PRIVATE src)
set_target_properties(molink-core-process-prepare-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
foreach(uvp_config ${CMAKE_CONFIGURATION_TYPES})
  string(TOUPPER ${uvp_config} uvp_config_upper)
  set_target_properties(molink-core-process-prepare-test PROPERTIES
    "RUNTIME_OUTPUT_DIRECTORY_${uvp_config_upper}" "${CMAKE_BINARY_DIR}")
endforeach()
add_test(NAME process_prepare COMMAND molink-core-process-prepare-test)

# Host-process probes main() used to answer itself: "is that pid alive" and
# "hand this URL to the browser". The pid half is asserted against real
# children on every host, so neither branch can rot into compile-only code.
add_executable(molink-core-host-process-test
  tests/host_process_test.cpp
  src/platform/host_process.cpp
)
target_include_directories(molink-core-host-process-test PRIVATE src)
set_target_properties(molink-core-host-process-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
foreach(uvp_config ${CMAKE_CONFIGURATION_TYPES})
  string(TOUPPER ${uvp_config} uvp_config_upper)
  set_target_properties(molink-core-host-process-test PROPERTIES
    "RUNTIME_OUTPUT_DIRECTORY_${uvp_config_upper}" "${CMAKE_BINARY_DIR}")
endforeach()
if(WIN32)
  # ShellExecuteA lives in shell32.
  target_link_libraries(molink-core-host-process-test PRIVATE shell32)
endif()
add_test(NAME host_process COMMAND molink-core-host-process-test)

# Resident set of the host process, the number the soak budget is measured
# against. Asserts a real reading rather than a compile-only stub.
add_executable(molink-core-process-memory-test
  tests/process_memory_test.cpp
  src/platform/process_memory.cpp
)
target_include_directories(molink-core-process-memory-test PRIVATE src)
set_target_properties(molink-core-process-memory-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
foreach(uvp_config ${CMAKE_CONFIGURATION_TYPES})
  string(TOUPPER ${uvp_config} uvp_config_upper)
  set_target_properties(molink-core-process-memory-test PROPERTIES
    "RUNTIME_OUTPUT_DIRECTORY_${uvp_config_upper}" "${CMAKE_BINARY_DIR}")
endforeach()
add_test(NAME process_memory COMMAND molink-core-process-memory-test)

# Cumulative host CPU time plus the sampler that turns two readings into a
# share. The live half fails when a platform returns 0 or a value that does
# not move; the sampler half pins the arithmetic with synthetic counters.
add_executable(molink-core-process-cpu-test
  tests/process_cpu_test.cpp
  src/platform/process_cpu.cpp
)
target_include_directories(molink-core-process-cpu-test PRIVATE src)
set_target_properties(molink-core-process-cpu-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
foreach(uvp_config ${CMAKE_CONFIGURATION_TYPES})
  string(TOUPPER ${uvp_config} uvp_config_upper)
  set_target_properties(molink-core-process-cpu-test PROPERTIES
    "RUNTIME_OUTPUT_DIRECTORY_${uvp_config_upper}" "${CMAKE_BINARY_DIR}")
endforeach()
add_test(NAME process_cpu COMMAND molink-core-process-cpu-test)

# Child processes the updater starts: exit codes from installers, a detached
# helper that must outlive the host, and the launch failure that used to look
# like success. Real processes on every host, so fork/exec and
# CreateProcessW are both exercised.
add_executable(molink-core-platform-child-process-test
  tests/platform_child_process_test.cpp
  src/platform/child_process.cpp
)
target_include_directories(molink-core-platform-child-process-test PRIVATE src)
set_target_properties(molink-core-platform-child-process-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
foreach(uvp_config ${CMAKE_CONFIGURATION_TYPES})
  string(TOUPPER ${uvp_config} uvp_config_upper)
  set_target_properties(molink-core-platform-child-process-test PROPERTIES
    "RUNTIME_OUTPUT_DIRECTORY_${uvp_config_upper}" "${CMAKE_BINARY_DIR}")
endforeach()
add_test(NAME platform_child_process
  COMMAND molink-core-platform-child-process-test)

# The executable bit the AppImage install step relies on. The mode change is a
# real chmod against a real file, so the Linux-only branch cannot rot into
# compile-only code; the Windows answer (existence, no mode bits) is what
# windows-core exercises.
add_executable(molink-core-platform-file-mode-test
  tests/platform_file_mode_test.cpp
  src/platform/file_mode.cpp
)
target_include_directories(molink-core-platform-file-mode-test PRIVATE src)
set_target_properties(molink-core-platform-file-mode-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
foreach(uvp_config ${CMAKE_CONFIGURATION_TYPES})
  string(TOUPPER ${uvp_config} uvp_config_upper)
  set_target_properties(molink-core-platform-file-mode-test PROPERTIES
    "RUNTIME_OUTPUT_DIRECTORY_${uvp_config_upper}" "${CMAKE_BINARY_DIR}")
endforeach()
add_test(NAME platform_file_mode
  COMMAND molink-core-platform-file-mode-test)

# The console hang-up guard: what happens to the diagnostic line when the
# console that owns the core disappears. POSIX raises a real SIGHUP and checks
# the event the callback receives; the Windows half compiles here and is
# installed by main() for real, so the test skips there (CTest 77).
add_executable(molink-core-platform-console-exit-test
  tests/platform_console_exit_test.cpp
  src/platform/console_exit_windows.cpp
  src/platform/console_exit_posix.cpp
)
target_include_directories(molink-core-platform-console-exit-test PRIVATE src)
set_target_properties(molink-core-platform-console-exit-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
foreach(uvp_config ${CMAKE_CONFIGURATION_TYPES})
  string(TOUPPER ${uvp_config} uvp_config_upper)
  set_target_properties(molink-core-platform-console-exit-test PROPERTIES
    "RUNTIME_OUTPUT_DIRECTORY_${uvp_config_upper}" "${CMAKE_BINARY_DIR}")
endforeach()
add_test(NAME platform_console_exit
  COMMAND molink-core-platform-console-exit-test)
set_tests_properties(platform_console_exit PROPERTIES SKIP_RETURN_CODE 77)

# The exclusive reservation of a staging file. The interesting branch is the
# one CI cannot run here (the wide Windows path), so the POSIX half asserts the
# real descriptor, the EEXIST collision and mode 0600; windows-core builds the
# other half from the same source.
add_executable(molink-core-platform-file-descriptor-test
  tests/platform_file_descriptor_test.cpp
  src/platform/file_descriptor.cpp
)
target_include_directories(molink-core-platform-file-descriptor-test PRIVATE src)
set_target_properties(molink-core-platform-file-descriptor-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
foreach(uvp_config ${CMAKE_CONFIGURATION_TYPES})
  string(TOUPPER ${uvp_config} uvp_config_upper)
  set_target_properties(molink-core-platform-file-descriptor-test PROPERTIES
    "RUNTIME_OUTPUT_DIRECTORY_${uvp_config_upper}" "${CMAKE_BINARY_DIR}")
endforeach()
add_test(NAME platform_file_descriptor
  COMMAND molink-core-platform-file-descriptor-test)


# Which local addresses are worth advertising and in what order. The rules are
# pure, so the Windows and POSIX answers are asserted on every CI host; the
# enumeration half only needs to satisfy the invariants on a real machine.
add_executable(molink-core-platform-net-addresses-test
  tests/platform_net_addresses_test.cpp
  src/platform/net_addresses.cpp
)
target_include_directories(molink-core-platform-net-addresses-test PRIVATE src)
if(WIN32)
  # GetAdaptersAddresses lives in IP Helper, inet_pton/inet_ntop in Winsock.
  target_link_libraries(molink-core-platform-net-addresses-test PRIVATE
    ws2_32 iphlpapi)
endif()
set_target_properties(molink-core-platform-net-addresses-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
foreach(uvp_config ${CMAKE_CONFIGURATION_TYPES})
  string(TOUPPER ${uvp_config} uvp_config_upper)
  set_target_properties(molink-core-platform-net-addresses-test PROPERTIES
    "RUNTIME_OUTPUT_DIRECTORY_${uvp_config_upper}" "${CMAKE_BINARY_DIR}")
endforeach()
add_test(NAME platform_net_addresses
  COMMAND molink-core-platform-net-addresses-test)

# Resolving a host to a numeric literal and reading the source address a route
# picks. Literals only, so no DNS and no fixed network layout is assumed.
add_executable(molink-core-platform-host-address-test
  tests/platform_host_address_test.cpp
  src/platform/host_address.cpp
)
target_include_directories(molink-core-platform-host-address-test PRIVATE src)
if(WIN32)
  # inet_ntop/inet_pton and the socket calls live in Winsock.
  target_link_libraries(molink-core-platform-host-address-test PRIVATE ws2_32)
endif()
set_target_properties(molink-core-platform-host-address-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
foreach(uvp_config ${CMAKE_CONFIGURATION_TYPES})
  string(TOUPPER ${uvp_config} uvp_config_upper)
  set_target_properties(molink-core-platform-host-address-test PROPERTIES
    "RUNTIME_OUTPUT_DIRECTORY_${uvp_config_upper}" "${CMAKE_BINARY_DIR}")
endforeach()
add_test(NAME platform_host_address
  COMMAND molink-core-platform-host-address-test)

# Linux desktop session classification. Pure environment parsing: a Wayland
# host can state that only XWayland applications are reachable instead of
# silently degrading, and every variable combination is covered here.
add_executable(molink-core-session-type-test
  tests/session_type_test.cpp
)
target_include_directories(molink-core-session-type-test PRIVATE src)
set_target_properties(molink-core-session-type-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
foreach(uvp_config ${CMAKE_CONFIGURATION_TYPES})
  string(TOUPPER ${uvp_config} uvp_config_upper)
  set_target_properties(molink-core-session-type-test PROPERTIES
    "RUNTIME_OUTPUT_DIRECTORY_${uvp_config_upper}" "${CMAKE_BINARY_DIR}")
endforeach()
add_test(NAME session_type COMMAND molink-core-session-type-test)

# Relative (trackpad / virtual mouse) movement and sensitivity conversion.
add_executable(molink-core-trackpad-mouse-test
  tests/trackpad_mouse_test.cpp
  "${CMAKE_CURRENT_SOURCE_DIR}/../shell/windows/trackpad_mouse.cpp"
)
target_include_directories(molink-core-trackpad-mouse-test PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/../shell/windows")
set_target_properties(molink-core-trackpad-mouse-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
add_test(NAME trackpad_mouse COMMAND molink-core-trackpad-mouse-test)

# Service registration: the path staleness rule is pure and shared with the
# status endpoint (Win32/systemd orchestration stays in the core).
add_executable(molink-core-service-control-test
  tests/service_control_test.cpp
  src/service_control.cpp
  src/platform/service_windows.cpp
  src/platform/service_linux.cpp
  src/platform/service_other.cpp
)
target_include_directories(molink-core-service-control-test PRIVATE src)
if(WIN32)
  target_link_libraries(molink-core-service-control-test PRIVATE
    advapi32 shell32 wtsapi32)
endif()
set_target_properties(molink-core-service-control-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
add_test(NAME service_control COMMAND molink-core-service-control-test)

# Service-name isolation: the data directory, log/pid paths and Global\ object
# names are derived from the service name by a Win32-free helper, so the full
# product and the host-only product can be installed side by side. Shared with
# molink-service and molink-helper (both build the same .cpp).
add_executable(molink-core-service-paths-test
  tests/service_paths_test.cpp
  "${CMAKE_CURRENT_SOURCE_DIR}/../shell/windows/service/service_paths.cpp"
)
target_include_directories(molink-core-service-paths-test PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/../shell/windows/service")
set_target_properties(molink-core-service-paths-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
add_test(NAME service_paths COMMAND molink-core-service-paths-test)

# The weight-based QoS controller: viewer feedback in, budget scale out.
add_executable(molink-core-stream-qos-test
  tests/stream_qos_test.cpp
)
target_include_directories(molink-core-stream-qos-test PRIVATE src)
set_target_properties(molink-core-stream-qos-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
add_test(NAME stream_qos COMMAND molink-core-stream-qos-test)

# Control backlog bookkeeping for websocket writers without per-message
# completion callbacks (h2/h3/framework websocket connections).
add_executable(molink-core-ws-control-ledger-test
  tests/ws_control_ledger_test.cpp
)
target_include_directories(molink-core-ws-control-ledger-test PRIVATE src)
set_target_properties(molink-core-ws-control-ledger-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
add_test(NAME ws_control_ledger COMMAND molink-core-ws-control-ledger-test)

# The native picture path: tiles compose into the shell's shared surface.
add_executable(molink-core-surface-test
  tests/surface_compositor_test.cpp
  src/surface/frame_surface.cpp
  src/surface/surface_compositor.cpp
  src/platform/shared_mapping.cpp
  src/platform/platform_host.cpp
  src/capture/av1_frame.cpp
  src/protocol/frame_packet.cpp
)
target_include_directories(molink-core-surface-test PRIVATE src)
if(MOLINK_HAVE_ZLIB)
  target_compile_definitions(molink-core-surface-test PRIVATE MOLINK_HAVE_ZLIB=1)
  target_link_libraries(molink-core-surface-test PRIVATE ZLIB::ZLIB)
endif()
set_target_properties(molink-core-surface-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
add_test(NAME surface_compositor COMMAND molink-core-surface-test)

# The rate-driven quality controller: preset in, viewer frame rate out.
add_executable(molink-core-rate-quality-test
  tests/rate_quality_test.cpp
)
target_include_directories(molink-core-rate-quality-test PRIVATE src)
set_target_properties(molink-core-rate-quality-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
add_test(NAME rate_quality COMMAND molink-core-rate-quality-test)

# A held stream picture (encode_stream true, empty packet) must not become
# an empty tile frame: encode_capture_frame reports held and the capture skips
# the publish. Pure frame_encode.cpp, no AV1 SDK needed.
find_package(ZLIB MODULE QUIET)
add_executable(molink-core-frame-hold-test
  tests/frame_hold_test.cpp
  src/capture/frame_encode.cpp
  src/capture/dirty_rects.cpp
  src/capture/av1_frame.cpp
  src/protocol/frame_packet.cpp
  src/compression.cpp
)
target_include_directories(molink-core-frame-hold-test PRIVATE src)
if(ZLIB_FOUND)
  target_compile_definitions(molink-core-frame-hold-test PRIVATE
    MOLINK_HAVE_ZLIB=1)
  target_link_libraries(molink-core-frame-hold-test PRIVATE ZLIB::ZLIB)
endif()
set_target_properties(molink-core-frame-hold-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
add_test(NAME frame_hold COMMAND molink-core-frame-hold-test)

# The libvpx stream encoder: keyframe, then cheaper deltas. Skips without a
# libvpx build.
add_executable(molink-core-vpx-stream-test
  tests/vpx_stream_test.cpp
  src/capture/vpx_stream_encoder.cpp
)
target_include_directories(molink-core-vpx-stream-test PRIVATE src)
if(MOLINK_HAVE_VPX)
  target_compile_definitions(molink-core-vpx-stream-test PRIVATE
    MOLINK_HAVE_VPX=1)
  target_include_directories(molink-core-vpx-stream-test PRIVATE
    ${VPX_INCLUDE_DIR})
  target_link_libraries(molink-core-vpx-stream-test PRIVATE ${VPX_LIBRARY})
endif()
set_target_properties(molink-core-vpx-stream-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
add_test(NAME vpx_stream COMMAND molink-core-vpx-stream-test)

# Two libvpx streams alive over the same frames, decoded back independently:
# the host half of the union routing (one encoder per viewer codec). Skips
# without a libvpx build. `--bench` prints the 1080p pair cost.
add_executable(molink-core-stream-pair-test
  tests/stream_pair_test.cpp
  src/capture/vpx_stream_encoder.cpp
)
target_include_directories(molink-core-stream-pair-test PRIVATE src)
if(MOLINK_HAVE_VPX)
  target_compile_definitions(molink-core-stream-pair-test PRIVATE
    MOLINK_HAVE_VPX=1)
  target_include_directories(molink-core-stream-pair-test PRIVATE
    ${VPX_INCLUDE_DIR})
  target_link_libraries(molink-core-stream-pair-test PRIVATE ${VPX_LIBRARY})
endif()
set_target_properties(molink-core-stream-pair-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
add_test(NAME stream_pair COMMAND molink-core-stream-pair-test)

# WebTransport loopback: a real session over loopback QUIC, both halves of the
# transport (reliable stream + fragmented datagrams). Skips without HTTP/3.
if(MOLINK_HAVE_WEBTRANSPORT AND OpenSSL_FOUND)
  add_executable(molink-core-wt-loopback-test
    tests/wt_loopback_test.cpp
    src/transport/wt_transport.cpp
    src/transport/wt_framing.cpp
    src/transport/stream_transport.cpp
    src/protocol/frame_packet.cpp
    src/tls_identity.cpp
    src/diag_log.cpp
  )
  target_include_directories(molink-core-wt-loopback-test PRIVATE src)
  target_compile_definitions(molink-core-wt-loopback-test PRIVATE
    MOLINK_HAVE_WEBTRANSPORT=1 MOLINK_HAVE_OPENSSL=1)
  if(UVP_UVCPP_PREFIX)
    target_include_directories(molink-core-wt-loopback-test PRIVATE
      "${UVP_UVCPP_PREFIX}/include")
    target_link_directories(molink-core-wt-loopback-test PRIVATE
      "${UVP_UVCPP_PREFIX}/lib")
  endif()
  target_link_libraries(molink-core-wt-loopback-test PRIVATE
    ${UVP_UVCPP_TARGET} OpenSSL::SSL OpenSSL::Crypto)
  set_target_properties(molink-core-wt-loopback-test PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}"
    BUILD_RPATH "${UVP_UVCPP_LIBDIR}")
  foreach(uvp_config ${CMAKE_CONFIGURATION_TYPES})
    string(TOUPPER "${uvp_config}" uvp_config_upper)
    set_target_properties(molink-core-wt-loopback-test PROPERTIES
      "RUNTIME_OUTPUT_DIRECTORY_${uvp_config_upper}" "${CMAKE_BINARY_DIR}")
  endforeach()
  if(UNIX AND NOT APPLE)
    target_link_options(molink-core-wt-loopback-test PRIVATE
      "LINKER:--disable-new-dtags")
  endif()
  add_test(NAME wt_loopback COMMAND molink-core-wt-loopback-test)
  set_tests_properties(wt_loopback PROPERTIES SKIP_RETURN_CODE 77)
endif()

# Datagram framing for WebTransport: pure byte handling, no libuvcpp needed.
add_executable(molink-core-wt-framing-test
  tests/wt_framing_test.cpp
  src/transport/wt_framing.cpp
)
target_include_directories(molink-core-wt-framing-test PRIVATE src)
set_target_properties(molink-core-wt-framing-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
add_test(NAME wt_framing COMMAND molink-core-wt-framing-test)

# The unified encoder face is policy only: the ladder and the backend list.
add_executable(molink-core-video-encoder-test
  tests/video_encoder_test.cpp
  src/capture/av1_encoder.cpp
  src/capture/vpx_stream_encoder.cpp
)
target_include_directories(molink-core-video-encoder-test PRIVATE src)
set_target_properties(molink-core-video-encoder-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
add_test(NAME video_encoder COMMAND molink-core-video-encoder-test)

# The GPU-to-CPU hand-over is pure policy over two encoders, so it builds and
# runs without a GPU (or even an encoder library) present.
add_executable(molink-core-av1-stream-fallback-test
  tests/av1_stream_fallback_test.cpp
)
target_include_directories(molink-core-av1-stream-fallback-test PRIVATE src)
set_target_properties(molink-core-av1-stream-fallback-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
add_test(NAME av1_stream_fallback COMMAND molink-core-av1-stream-fallback-test)

# The synthetic source renders one picture and feeds both the tile payload and
# the stream encoder from it; this pins that they describe the same pixels.
add_executable(molink-core-test-pattern-test
  tests/test_pattern_test.cpp
  src/test_pattern.cpp
  src/protocol/frame_packet.cpp
)
target_include_directories(molink-core-test-pattern-test PRIVATE src)
set_target_properties(molink-core-test-pattern-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
add_test(NAME test_pattern COMMAND molink-core-test-pattern-test)

# The host-side frame clock is pure scheduling, so it needs no transport.
add_executable(molink-core-video-push-test
  tests/video_push_test.cpp
)
target_include_directories(molink-core-video-push-test PRIVATE src)
set_target_properties(molink-core-video-push-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
add_test(NAME video_push COMMAND molink-core-video-push-test)

# The logical channel API is backward-compatible with existing transports.
add_executable(molink-core-session-channel-test
  tests/session_transport_channel_test.cpp
)
target_include_directories(molink-core-session-channel-test PRIVATE src)
set_target_properties(molink-core-session-channel-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
add_test(NAME session_channel COMMAND molink-core-session-channel-test)

# Frame sending must never dereference a transport that teardown already
# released (issue #146). Pure state: fake transport, no libuvcpp or network.
add_executable(molink-core-video-send-test
  tests/video_send_test.cpp
  src/transport/video_send.cpp
  src/protocol/frame_packet.cpp
)
target_include_directories(molink-core-video-send-test PRIVATE src)
set_target_properties(molink-core-video-send-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
add_test(NAME video_send COMMAND molink-core-video-send-test)

# The sender-side half of "stream reject no-keyframe key=0": a delta with no
# reference picture for this session becomes one keyframe request, never a
# silently dropped frame, and the packet key bit comes from the frame header.
add_executable(molink-core-keyframe-bootstrap-test
  tests/keyframe_bootstrap_test.cpp
  src/transport/video_send.cpp
  src/protocol/frame_packet.cpp
)
target_include_directories(molink-core-keyframe-bootstrap-test PRIVATE src)
set_target_properties(molink-core-keyframe-bootstrap-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
add_test(NAME keyframe_bootstrap COMMAND molink-core-keyframe-bootstrap-test)

# Send-thread tile deflate: capability gate, raw fallback and the exact
# per-tile round trip. Exits 77 when the build has no zlib.
find_package(ZLIB MODULE QUIET)
add_executable(molink-core-tile-deflate-test
  tests/tile_deflate_test.cpp
  src/transport/tile_deflate.cpp
  src/compression.cpp
  src/protocol/frame_packet.cpp
)
target_include_directories(molink-core-tile-deflate-test PRIVATE src)
if(ZLIB_FOUND)
  target_compile_definitions(molink-core-tile-deflate-test PRIVATE
    MOLINK_HAVE_ZLIB=1)
  target_link_libraries(molink-core-tile-deflate-test PRIVATE ZLIB::ZLIB)
endif()
set_target_properties(molink-core-tile-deflate-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
add_test(NAME tile_deflate COMMAND molink-core-tile-deflate-test)
set_tests_properties(tile_deflate PROPERTIES SKIP_RETURN_CODE 77)

# Channel queues are transport-independent and enforce Phase 1 backpressure.
add_executable(molink-core-channel-scheduler-test
  tests/channel_scheduler_test.cpp
  src/transport/channel_scheduler.cpp
)
target_include_directories(molink-core-channel-scheduler-test PRIVATE src)
set_target_properties(molink-core-channel-scheduler-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
add_test(NAME channel_scheduler COMMAND molink-core-channel-scheduler-test)

# A bounded TCP queue may drop video but must never drop reliable traffic.
add_executable(molink-core-tcp-backlog-test
  tests/tcp_backlog_test.cpp
)
target_include_directories(molink-core-tcp-backlog-test PRIVATE src)
set_target_properties(molink-core-tcp-backlog-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
add_test(NAME tcp_backlog COMMAND molink-core-tcp-backlog-test)

# Shared websocket write window for the h1, h2 (RFC 8441) and h3 (RFC 9220)
# writers, plus the compile-time probe for pending_send_bytes().
add_executable(molink-core-ws-send-window-test
  tests/ws_send_window_test.cpp
)
target_include_directories(molink-core-ws-send-window-test PRIVATE src)
if(UVP_UVCPP_PREFIX)
  target_include_directories(molink-core-ws-send-window-test PRIVATE
    "${UVP_UVCPP_PREFIX}/include")
  if(EXISTS "${UVP_UVCPP_PREFIX}/include/http2/uvcpp_h2_ws_connection.h")
    target_compile_definitions(molink-core-ws-send-window-test PRIVATE
      MOLINK_HAVE_H2_WS=1)
  endif()
  if(EXISTS "${UVP_UVCPP_PREFIX}/include/http3/uvcpp_h3_ws_connection.h")
    target_compile_definitions(molink-core-ws-send-window-test PRIVATE
      MOLINK_HAVE_H3_WS=1)
  endif()
endif()
set_target_properties(molink-core-ws-send-window-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
add_test(NAME ws_send_window COMMAND molink-core-ws-send-window-test)

# The relay/ICE split is pure routing: no libuvcpp and no sockets.
add_executable(molink-core-switchable-test
  tests/switchable_transport_test.cpp
  src/transport/switchable_transport.cpp
  src/transport/channel_scheduler.cpp
  src/protocol/frame_packet.cpp
)
target_include_directories(molink-core-switchable-test PRIVATE src)
set_target_properties(molink-core-switchable-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
foreach(uvp_config ${CMAKE_CONFIGURATION_TYPES})
  string(TOUPPER "${uvp_config}" uvp_config_upper)
  set_target_properties(molink-core-switchable-test PROPERTIES
    "RUNTIME_OUTPUT_DIRECTORY_${uvp_config_upper}" "${CMAKE_BINARY_DIR}")
endforeach()
add_test(NAME switchable COMMAND molink-core-switchable-test)

# Whether control and file traffic ended up on QUIC, and why not when they did
# not. Pure decision: fake carriers, no sockets, no libuvcpp.
add_executable(molink-core-dataplane-test
  tests/dataplane_test.cpp
  src/transport/dataplane.cpp
)
target_include_directories(molink-core-dataplane-test PRIVATE src)
set_target_properties(molink-core-dataplane-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
foreach(uvp_config ${CMAKE_CONFIGURATION_TYPES})
  string(TOUPPER "${uvp_config}" uvp_config_upper)
  set_target_properties(molink-core-dataplane-test PROPERTIES
    "RUNTIME_OUTPUT_DIRECTORY_${uvp_config_upper}" "${CMAKE_BINARY_DIR}")
endforeach()
add_test(NAME dataplane COMMAND molink-core-dataplane-test)

# The bounded write path of a QUIC stream: an in-flight window, FIFO release,
# the reliable-control backlog that drains as completions arrive, the oversize
# exception and the failed-completion close. Fake writer, no sockets; diag_log
# has no dependencies beyond the standard library.
add_executable(molink-core-stream-budget-test
  tests/stream_transport_budget_test.cpp
  src/transport/stream_transport.cpp
  src/protocol/frame_packet.cpp
  src/diag_log.cpp
)
target_include_directories(molink-core-stream-budget-test PRIVATE src)
set_target_properties(molink-core-stream-budget-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
foreach(uvp_config ${CMAKE_CONFIGURATION_TYPES})
  string(TOUPPER "${uvp_config}" uvp_config_upper)
  set_target_properties(molink-core-stream-budget-test PROPERTIES
    "RUNTIME_OUTPUT_DIRECTORY_${uvp_config_upper}" "${CMAKE_BINARY_DIR}")
endforeach()
add_test(NAME stream_budget COMMAND molink-core-stream-budget-test)

# This test compiles the production file-transfer implementation, which needs
# libuvcpp's WebApp JSON header. Keep it out of dependency-free test builds;
# the core build has already resolved UVP_UVCPP_TARGET and provides the header.
if(MOLINK_BUILD_CORE AND UVP_UVCPP_TARGET)
  add_executable(molink-core-file-transfer-backpressure-test
    tests/file_transfer_backpressure_test.cpp
    src/file_transfer.cpp
    src/directory_listing.cpp
    src/diag_log.cpp
    src/download_root.cpp
    src/platform/file_descriptor.cpp
    src/platform/platform_executable.cpp
    src/platform/file_info.cpp
    src/util.cpp
  )
  molink_link_endpoint_text(molink-core-file-transfer-backpressure-test)
  target_include_directories(molink-core-file-transfer-backpressure-test PRIVATE
    src ${UVP_UVCPP_PREFIX}/include)
  # The test needs libuvcpp's JSON header, not its symbols: linking the
  # library would drag in libuv (and fail on macOS runners without it).
  set_target_properties(molink-core-file-transfer-backpressure-test PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
  add_test(NAME file_transfer_backpressure
    COMMAND molink-core-file-transfer-backpressure-test)

  # Path normalisation, volume enumeration and the "any folder" listing. The
  # path rules are pure string code, so the Windows cases run on every host.
  add_executable(molink-core-file-browse-test
    tests/file_browse_test.cpp
    src/file_transfer.cpp
    src/directory_listing.cpp
    src/diag_log.cpp
    src/download_root.cpp
    src/platform/file_descriptor.cpp
    src/platform/platform_executable.cpp
    src/platform/file_info.cpp
    src/util.cpp
  )
  molink_link_endpoint_text(molink-core-file-browse-test)
  target_include_directories(molink-core-file-browse-test PRIVATE
    src ${UVP_UVCPP_PREFIX}/include)
  set_target_properties(molink-core-file-browse-test PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
  add_test(NAME file_browse COMMAND molink-core-file-browse-test)
endif()

# NVENC smoke test: encodes one rectangle and writes the AV1 OBU. Exit 77 on
# machines without an AV1-capable NVIDIA GPU (CTest marks it skipped).
if(MOLINK_HAVE_NVENC)
  add_executable(molink-core-nvenc-test
    tests/nvenc_test.cpp
    src/capture/nvenc_av1_encoder.cpp
    src/platform/nvenc_api_win32.cpp
    src/platform/nvenc_api_posix.cpp
  )
  target_include_directories(molink-core-nvenc-test PRIVATE
    src ${NVENC_INCLUDE_DIR})
  if(WIN32)
    target_link_libraries(molink-core-nvenc-test PRIVATE d3d11 dxgi dxguid)
  else()
    target_link_libraries(molink-core-nvenc-test PRIVATE ${CMAKE_DL_LIBS})
  endif()
  set_target_properties(molink-core-nvenc-test PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
  foreach(uvp_config ${CMAKE_CONFIGURATION_TYPES})
    string(TOUPPER "${uvp_config}" uvp_config_upper)
    set_target_properties(molink-core-nvenc-test PROPERTIES
      "RUNTIME_OUTPUT_DIRECTORY_${uvp_config_upper}" "${CMAKE_BINARY_DIR}")
  endforeach()
  add_test(NAME nvenc COMMAND molink-core-nvenc-test)
  set_tests_properties(nvenc PROPERTIES SKIP_RETURN_CODE 77)

  # The low-delay stream encoders: a keyframe, deltas, and a forced resync for
  # each codec the GPU reports. Exit 77 on machines without NVENC.
  add_executable(molink-core-nvenc-stream-test
    tests/nvenc_stream_test.cpp
    src/capture/nvenc_av1_encoder.cpp
    src/capture/av1_encoder.cpp
    src/capture/vpx_stream_encoder.cpp
    src/platform/nvenc_api_win32.cpp
    src/platform/nvenc_api_posix.cpp
  )
  target_include_directories(molink-core-nvenc-stream-test PRIVATE
    src ${NVENC_INCLUDE_DIR})
  target_compile_definitions(molink-core-nvenc-stream-test PRIVATE
    MOLINK_HAVE_NVENC=1)
  if(WIN32)
    target_link_libraries(molink-core-nvenc-stream-test PRIVATE d3d11 dxgi dxguid)
  else()
    target_link_libraries(molink-core-nvenc-stream-test PRIVATE ${CMAKE_DL_LIBS})
  endif()
  set_target_properties(molink-core-nvenc-stream-test PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
  foreach(uvp_config ${CMAKE_CONFIGURATION_TYPES})
    string(TOUPPER "${uvp_config}" uvp_config_upper)
    set_target_properties(molink-core-nvenc-stream-test PROPERTIES
      "RUNTIME_OUTPUT_DIRECTORY_${uvp_config_upper}" "${CMAKE_BINARY_DIR}")
  endforeach()
  add_test(NAME nvenc_stream COMMAND molink-core-nvenc-stream-test)
  set_tests_properties(nvenc_stream PROPERTIES SKIP_RETURN_CODE 77)
endif()

# WebRTC loopback: the host session against a peer that speaks the browser's
# side of the handshake, all in one process over loopback ICE.
if(MOLINK_ENABLE_WEBRTC)
  add_executable(molink-core-webrtc-loopback-test
    tests/webrtc_loopback_test.cpp
    src/webrtc/rtc_session.cpp
  )
  target_include_directories(molink-core-webrtc-loopback-test PRIVATE src)
  target_compile_definitions(molink-core-webrtc-loopback-test PRIVATE
    MOLINK_HAVE_WEBRTC=1)
  target_link_libraries(molink-core-webrtc-loopback-test PRIVATE
    LibDataChannel::LibDataChannel)
  set_target_properties(molink-core-webrtc-loopback-test PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
  add_test(NAME webrtc_loopback COMMAND molink-core-webrtc-loopback-test)
endif()

# The round-trip test needs both halves of the AV1 SDK.
if(MOLINK_SVT_AV1_FOUND AND MOLINK_DAV1D_FOUND)
  add_executable(molink-core-av1-test
    tests/av1_roundtrip_test.cpp
    src/capture/av1_encoder.cpp
    src/capture/vpx_stream_encoder.cpp
  )
  target_include_directories(molink-core-av1-test PRIVATE
    src ${SVT_AV1_INCLUDE_DIR} ${DAV1D_INCLUDE_DIR})
  target_compile_definitions(molink-core-av1-test PRIVATE MOLINK_HAVE_SVT_AV1=1)
  target_link_libraries(molink-core-av1-test PRIVATE
    ${SVT_AV1_LIBRARY} ${DAV1D_LIBRARY})
  set_target_properties(molink-core-av1-test PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
  foreach(uvp_config ${CMAKE_CONFIGURATION_TYPES})
    string(TOUPPER "${uvp_config}" uvp_config_upper)
    set_target_properties(molink-core-av1-test PROPERTIES
      "RUNTIME_OUTPUT_DIRECTORY_${uvp_config_upper}" "${CMAKE_BINARY_DIR}")
  endforeach()
  add_test(NAME av1_roundtrip COMMAND molink-core-av1-test)

  add_executable(molink-core-av1-frame-test
    tests/av1_frame_test.cpp
    src/capture/av1_frame.cpp
    src/capture/av1_encoder.cpp
    src/capture/vpx_stream_encoder.cpp
    src/protocol/frame_packet.cpp
  )
  target_include_directories(molink-core-av1-frame-test PRIVATE
    src ${SVT_AV1_INCLUDE_DIR} ${DAV1D_INCLUDE_DIR})
  target_compile_definitions(molink-core-av1-frame-test PRIVATE
    MOLINK_HAVE_SVT_AV1=1 MOLINK_HAVE_DAV1D=1)
  target_link_libraries(molink-core-av1-frame-test PRIVATE
    ${SVT_AV1_LIBRARY} ${DAV1D_LIBRARY})
  set_target_properties(molink-core-av1-frame-test PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
  foreach(uvp_config ${CMAKE_CONFIGURATION_TYPES})
    string(TOUPPER "${uvp_config}" uvp_config_upper)
    set_target_properties(molink-core-av1-frame-test PROPERTIES
      "RUNTIME_OUTPUT_DIRECTORY_${uvp_config_upper}" "${CMAKE_BINARY_DIR}")
  endforeach()
  add_test(NAME av1_frame COMMAND molink-core-av1-frame-test)

  add_executable(molink-core-av1-stream-test
    tests/av1_stream_test.cpp
    src/capture/av1_frame.cpp
    src/capture/av1_encoder.cpp
    src/capture/vpx_stream_encoder.cpp
    src/protocol/frame_packet.cpp
  )
  target_include_directories(molink-core-av1-stream-test PRIVATE
    src ${SVT_AV1_INCLUDE_DIR} ${DAV1D_INCLUDE_DIR})
  target_compile_definitions(molink-core-av1-stream-test PRIVATE
    MOLINK_HAVE_SVT_AV1=1 MOLINK_HAVE_DAV1D=1)
  target_link_libraries(molink-core-av1-stream-test PRIVATE
    ${SVT_AV1_LIBRARY} ${DAV1D_LIBRARY})
  set_target_properties(molink-core-av1-stream-test PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
  foreach(uvp_config ${CMAKE_CONFIGURATION_TYPES})
    string(TOUPPER "${uvp_config}" uvp_config_upper)
    set_target_properties(molink-core-av1-stream-test PROPERTIES
      "RUNTIME_OUTPUT_DIRECTORY_${uvp_config_upper}" "${CMAKE_BINARY_DIR}")
  endforeach()
  add_test(NAME av1_stream COMMAND molink-core-av1-stream-test)

  # What a CPU-only host really pays for AV1: build and run it by hand, it is
  # not part of ctest (wall-clock numbers on a shared runner are noise).
  add_executable(molink-av1-bench EXCLUDE_FROM_ALL
    tests/av1_bench.cpp
    src/capture/av1_encoder.cpp
    src/capture/vpx_stream_encoder.cpp)
  target_include_directories(molink-av1-bench PRIVATE src ${SVT_AV1_INCLUDE_DIR})
  target_compile_definitions(molink-av1-bench PRIVATE MOLINK_HAVE_SVT_AV1=1)
  target_link_libraries(molink-av1-bench PRIVATE ${SVT_AV1_LIBRARY})
  set_target_properties(molink-av1-bench PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")


  # Capture-side split: large changes become AV1 patches, small ones stay
  # tiles. This exercises frame_encode.cpp with the real encoder.
  find_package(ZLIB MODULE QUIET)
  add_executable(molink-core-frame-encode-av1-test
    tests/frame_encode_av1_test.cpp
    src/capture/frame_encode.cpp
    src/capture/dirty_rects.cpp
    src/capture/av1_frame.cpp
    src/capture/av1_encoder.cpp
    src/capture/vpx_stream_encoder.cpp
    src/protocol/frame_packet.cpp
    src/compression.cpp
  )
  target_include_directories(molink-core-frame-encode-av1-test PRIVATE
    src ${SVT_AV1_INCLUDE_DIR} ${DAV1D_INCLUDE_DIR})
  target_compile_definitions(molink-core-frame-encode-av1-test PRIVATE
    MOLINK_HAVE_SVT_AV1=1 MOLINK_HAVE_DAV1D=1)
  target_link_libraries(molink-core-frame-encode-av1-test PRIVATE
    ${SVT_AV1_LIBRARY} ${DAV1D_LIBRARY})
  if(ZLIB_FOUND)
    target_compile_definitions(molink-core-frame-encode-av1-test PRIVATE
      MOLINK_HAVE_ZLIB=1)
    target_link_libraries(molink-core-frame-encode-av1-test PRIVATE ZLIB::ZLIB)
  endif()
  set_target_properties(molink-core-frame-encode-av1-test PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
  foreach(uvp_config ${CMAKE_CONFIGURATION_TYPES})
    string(TOUPPER "${uvp_config}" uvp_config_upper)
    set_target_properties(molink-core-frame-encode-av1-test PROPERTIES
      "RUNTIME_OUTPUT_DIRECTORY_${uvp_config_upper}" "${CMAKE_BINARY_DIR}")
  endforeach()
  add_test(NAME frame_encode_av1 COMMAND molink-core-frame-encode-av1-test)
endif()

# QUIC transport loopback: one QUIC bidirectional stream carries MOLK packets
# between a server and a client on 127.0.0.1. It needs libuvcpp built with QUIC
# (ngtcp2 + the OpenSSL 3.2 QUIC API) and OpenSSL for the loopback certificate.
# When libuvcpp reports QUIC disabled the binary still builds, prints SKIP and
# exits 77, which CTest records as skipped.
if(MOLINK_BUILD_CORE AND OpenSSL_FOUND)
  add_executable(molink-core-quic-loopback-test
    tests/quic_loopback_test.cpp
    src/transport/stream_transport.cpp
    src/transport/quic_listener.cpp
    src/protocol/frame_packet.cpp
    src/tls_identity.cpp
    src/diag_log.cpp
  )
  target_include_directories(molink-core-quic-loopback-test PRIVATE src)
  target_compile_definitions(molink-core-quic-loopback-test PRIVATE
    MOLINK_HAVE_OPENSSL=1)
  if(UVP_UVCPP_PREFIX)
    target_include_directories(molink-core-quic-loopback-test PRIVATE
      "${UVP_UVCPP_PREFIX}/include")
    target_link_directories(molink-core-quic-loopback-test PRIVATE
      "${UVP_UVCPP_PREFIX}/lib")
  endif()
  target_link_libraries(molink-core-quic-loopback-test PRIVATE
    ${UVP_UVCPP_TARGET} OpenSSL::SSL OpenSSL::Crypto)
  if(MINGW AND CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND
     CMAKE_CXX_COMPILER_VERSION VERSION_LESS 9)
    target_link_libraries(molink-core-quic-loopback-test PRIVATE stdc++fs)
  endif()
  set_target_properties(molink-core-quic-loopback-test PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}"
    BUILD_RPATH "${UVP_UVCPP_LIBDIR}")
  foreach(uvp_config ${CMAKE_CONFIGURATION_TYPES})
    string(TOUPPER "${uvp_config}" uvp_config_upper)
    set_target_properties(molink-core-quic-loopback-test PROPERTIES
      "RUNTIME_OUTPUT_DIRECTORY_${uvp_config_upper}" "${CMAKE_BINARY_DIR}")
  endforeach()
  if(UNIX AND NOT APPLE)
    # libuvcpp.so needs libllhttp.so from its own directory and carries no
    # RUNPATH, so keep a legacy RPATH: unlike RUNPATH it is inherited by
    # indirect dependencies.
    target_link_options(molink-core-quic-loopback-test PRIVATE
      "LINKER:--disable-new-dtags")
  endif()
  add_test(NAME quic_loopback COMMAND molink-core-quic-loopback-test)
  set_tests_properties(quic_loopback PROPERTIES SKIP_RETURN_CODE 77)
endif()

# Directory HTTP transport (issue #163): a heartbeat retrying against an
# unreachable directory used to leak one uv loop (epoll + signal pipes) per
# attempt because libuv's asynchronous getaddrinfo cannot be cancelled. After
# a few hours the descriptor table was exhausted, uv_loop_init failed halfway
# and the next uv_run dereferenced a NULL internal_fields. This test hangs a
# sentinel hostname in the resolver, drops RLIMIT_NOFILE, and requires the
# request path to survive 20000 failing rounds without growing its fd table.
if(MOLINK_BUILD_CORE AND UNIX AND OpenSSL_FOUND)
  add_executable(molink-core-directory-http-test
    tests/directory_http_test.cpp
    src/net/directory_http.cpp
  )
  target_include_directories(molink-core-directory-http-test PRIVATE src)
  if(UVP_UVCPP_PREFIX)
    target_include_directories(molink-core-directory-http-test PRIVATE
      "${UVP_UVCPP_PREFIX}/include")
    target_link_directories(molink-core-directory-http-test PRIVATE
      "${UVP_UVCPP_PREFIX}/lib")
  endif()
  target_link_libraries(molink-core-directory-http-test PRIVATE
    ${UVP_UVCPP_TARGET} OpenSSL::SSL OpenSSL::Crypto pthread)
  set_target_properties(molink-core-directory-http-test PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}"
    BUILD_RPATH "${UVP_UVCPP_LIBDIR}")
  foreach(uvp_config ${CMAKE_CONFIGURATION_TYPES})
    string(TOUPPER "${uvp_config}" uvp_config_upper)
    set_target_properties(molink-core-directory-http-test PROPERTIES
      "RUNTIME_OUTPUT_DIRECTORY_${uvp_config_upper}" "${CMAKE_BINARY_DIR}")
  endforeach()
  if(UNIX AND NOT APPLE)
    target_link_options(molink-core-directory-http-test PRIVATE
      "LINKER:--disable-new-dtags")
  endif()
  add_test(NAME directory_http COMMAND molink-core-directory-http-test)
endif()

# The "skip the server certificate check" switch. The request mapping is a
# pure function; the end-to-end half starts a self-signed HTTPS directory
# (openssl req -x509) and requires the strict attempt to fail, the opt-in to
# succeed, and a switch back to strict to rebuild the cached connection.
if(MOLINK_BUILD_CORE AND UNIX AND OpenSSL_FOUND)
  add_executable(molink-core-insecure-tls-test
    tests/insecure_tls_test.cpp
    src/net/directory_http.cpp
  )
  target_include_directories(molink-core-insecure-tls-test PRIVATE src)
  if(UVP_UVCPP_PREFIX)
    target_include_directories(molink-core-insecure-tls-test PRIVATE
      "${UVP_UVCPP_PREFIX}/include")
    target_link_directories(molink-core-insecure-tls-test PRIVATE
      "${UVP_UVCPP_PREFIX}/lib")
  endif()
  target_link_libraries(molink-core-insecure-tls-test PRIVATE
    ${UVP_UVCPP_TARGET} OpenSSL::SSL OpenSSL::Crypto pthread)
  set_target_properties(molink-core-insecure-tls-test PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}"
    BUILD_RPATH "${UVP_UVCPP_LIBDIR}")
  foreach(uvp_config ${CMAKE_CONFIGURATION_TYPES})
    string(TOUPPER "${uvp_config}" uvp_config_upper)
    set_target_properties(molink-core-insecure-tls-test PROPERTIES
      "RUNTIME_OUTPUT_DIRECTORY_${uvp_config_upper}" "${CMAKE_BINARY_DIR}")
  endforeach()
  if(UNIX AND NOT APPLE)
    target_link_options(molink-core-insecure-tls-test PRIVATE
      "LINKER:--disable-new-dtags")
  endif()
  add_test(NAME insecure_tls COMMAND molink-core-insecure-tls-test)
  set_tests_properties(insecure_tls PROPERTIES SKIP_RETURN_CODE 77)
endif()

# Connect-failure wording (issue #13): an unreachable directory used to report
# "no TLS session" for a refused port, a dead network and a broken handshake
# alike. The classification is a pure function over the libuv status and the
# peer-verification text; the second half drives the real request path against
# a closed port and a socket that closes mid-handshake.
if(MOLINK_BUILD_CORE AND UNIX AND OpenSSL_FOUND)
  add_executable(molink-core-directory-dial-test
    tests/directory_dial_test.cpp
    src/net/directory_http.cpp
  )
  target_include_directories(molink-core-directory-dial-test PRIVATE src)
  if(UVP_UVCPP_PREFIX)
    target_include_directories(molink-core-directory-dial-test PRIVATE
      "${UVP_UVCPP_PREFIX}/include")
    target_link_directories(molink-core-directory-dial-test PRIVATE
      "${UVP_UVCPP_PREFIX}/lib")
  endif()
  target_link_libraries(molink-core-directory-dial-test PRIVATE
    ${UVP_UVCPP_TARGET} OpenSSL::SSL OpenSSL::Crypto pthread)
  set_target_properties(molink-core-directory-dial-test PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}"
    BUILD_RPATH "${UVP_UVCPP_LIBDIR}")
  foreach(uvp_config ${CMAKE_CONFIGURATION_TYPES})
    string(TOUPPER "${uvp_config}" uvp_config_upper)
    set_target_properties(molink-core-directory-dial-test PROPERTIES
      "RUNTIME_OUTPUT_DIRECTORY_${uvp_config_upper}" "${CMAKE_BINARY_DIR}")
  endforeach()
  if(UNIX AND NOT APPLE)
    target_link_options(molink-core-directory-dial-test PRIVATE
      "LINKER:--disable-new-dtags")
  endif()
  add_test(NAME directory_dial COMMAND molink-core-directory-dial-test)
endif()

# Staged directory diagnostics: the registration/poll path used to surface a
# failed TLS handshake as a bare `server request failed (-104)`. Every dial
# now names its stage (`tcp_begin` / `tcp=ok ... tls_begin` / `tls_ok` /
# `tls_error=<code> kind=<...>`), SNI is set explicitly, TLS has its own
# client-side bound, and the fallback walks the resolver order with a bounded
# backoff. The pure half asserts the three failure classes from the task
# (handshake timeout / certificate failure / connection reset) and the
# fallback order; the live half reads the stage lines back from stderr.
if(MOLINK_BUILD_CORE AND UNIX AND OpenSSL_FOUND)
  add_executable(molink-core-directory-stage-test
    tests/directory_stage_test.cpp
    src/net/directory_http.cpp
  )
  target_include_directories(molink-core-directory-stage-test PRIVATE src)
  if(UVP_UVCPP_PREFIX)
    target_include_directories(molink-core-directory-stage-test PRIVATE
      "${UVP_UVCPP_PREFIX}/include")
    target_link_directories(molink-core-directory-stage-test PRIVATE
      "${UVP_UVCPP_PREFIX}/lib")
  endif()
  target_link_libraries(molink-core-directory-stage-test PRIVATE
    ${UVP_UVCPP_TARGET} OpenSSL::SSL OpenSSL::Crypto pthread)
  set_target_properties(molink-core-directory-stage-test PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}"
    BUILD_RPATH "${UVP_UVCPP_LIBDIR}")
  foreach(uvp_config ${CMAKE_CONFIGURATION_TYPES})
    string(TOUPPER "${uvp_config}" uvp_config_upper)
    set_target_properties(molink-core-directory-stage-test PROPERTIES
      "RUNTIME_OUTPUT_DIRECTORY_${uvp_config_upper}" "${CMAKE_BINARY_DIR}")
  endforeach()
  if(UNIX AND NOT APPLE)
    target_link_options(molink-core-directory-stage-test PRIVATE
      "LINKER:--disable-new-dtags")
  endif()
  add_test(NAME directory_stage COMMAND molink-core-directory-stage-test)
endif()

# ID-registration diagnostics (issue #157): a failed registration used to be
# reported only as "not registered with the directory" from the p2p layer. The
# transport now carries the status/code/Retry-After up, the registration path
# logs one structured line per attempt, and /api/server exposes last_error.
# This test runs a local fake directory through 200 / 409+code / 500 text /
# timeout, checks the formatted lines through an injected sink, and drives a
# real server_client through failure and success.
if(MOLINK_BUILD_CORE AND UNIX AND OpenSSL_FOUND AND UVP_UVCPP_TARGET)
  add_executable(molink-core-id-register-test
    tests/id_register_diagnostics_test.cpp
    src/net/directory_http.cpp
    src/net/id_register_diagnostics.cpp
    src/net/device_address.cpp
    src/net/endpoint.cpp
    src/server_status_json.cpp
    src/server_client.cpp
    src/auth_state.cpp
    src/settings.cpp
    src/config.cpp
    src/download_root.cpp
    src/platform/platform_executable.cpp
    src/platform/platform_host.cpp
    src/platform/file_info.cpp
    src/platform/net_addresses.cpp
    src/platform/host_address.cpp
    src/identity.cpp
    src/totp.cpp
    src/util.cpp
    src/transport/tls_pin.cpp
  )
  target_include_directories(molink-core-id-register-test PRIVATE
    src ${UVP_UVCPP_PREFIX}/include)
  target_link_directories(molink-core-id-register-test PRIVATE
    ${UVP_UVCPP_PREFIX}/lib)
  target_compile_definitions(molink-core-id-register-test PRIVATE
    MOLINK_HAVE_OPENSSL=1)
  target_link_libraries(molink-core-id-register-test PRIVATE
    ${UVP_UVCPP_TARGET} OpenSSL::SSL OpenSSL::Crypto pthread)
  set_target_properties(molink-core-id-register-test PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}"
    BUILD_RPATH "${UVP_UVCPP_LIBDIR}")
  foreach(uvp_config ${CMAKE_CONFIGURATION_TYPES})
    string(TOUPPER "${uvp_config}" uvp_config_upper)
    set_target_properties(molink-core-id-register-test PROPERTIES
      "RUNTIME_OUTPUT_DIRECTORY_${uvp_config_upper}" "${CMAKE_BINARY_DIR}")
  endforeach()
  if(UNIX AND NOT APPLE)
    target_link_options(molink-core-id-register-test PRIVATE
      "LINKER:--disable-new-dtags")
  endif()
  add_test(NAME id_register COMMAND molink-core-id-register-test)
endif()

# The device ID has one source of truth. Registration and every heartbeat write
# the directory's answer back to server.json, and /api/device, the home page
# and the logs all derive their value from public_device_id(). The test drives
# a real server_client against a scripted directory: a stale server.json is
# overwritten, the token and URL survive, and a heartbeat that changes the
# display id is persisted too.
if(MOLINK_BUILD_CORE AND UNIX AND OpenSSL_FOUND AND UVP_UVCPP_TARGET)
  add_executable(molink-core-id-source-test
    tests/id_source_of_truth_test.cpp
    src/net/directory_http.cpp
    src/net/id_register_diagnostics.cpp
    src/net/device_address.cpp
    src/net/endpoint.cpp
    src/server_status_json.cpp
    src/server_client.cpp
    src/auth_state.cpp
    src/settings.cpp
    src/config.cpp
    src/download_root.cpp
    src/platform/platform_executable.cpp
    src/platform/platform_host.cpp
    src/platform/file_info.cpp
    src/platform/net_addresses.cpp
    src/platform/host_address.cpp
    src/identity.cpp
    src/totp.cpp
    src/util.cpp
    src/transport/tls_pin.cpp
  )
  target_include_directories(molink-core-id-source-test PRIVATE
    src ${UVP_UVCPP_PREFIX}/include)
  target_link_directories(molink-core-id-source-test PRIVATE
    ${UVP_UVCPP_PREFIX}/lib)
  target_compile_definitions(molink-core-id-source-test PRIVATE
    MOLINK_HAVE_OPENSSL=1)
  target_link_libraries(molink-core-id-source-test PRIVATE
    ${UVP_UVCPP_TARGET} OpenSSL::SSL OpenSSL::Crypto pthread)
  set_target_properties(molink-core-id-source-test PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}"
    BUILD_RPATH "${UVP_UVCPP_LIBDIR}")
  foreach(uvp_config ${CMAKE_CONFIGURATION_TYPES})
    string(TOUPPER ${uvp_config} uvp_config_upper)
    set_target_properties(molink-core-id-source-test PROPERTIES
      "RUNTIME_OUTPUT_DIRECTORY_${uvp_config_upper}" "${CMAKE_BINARY_DIR}")
  endforeach()
  if(UNIX AND NOT APPLE)
    target_link_options(molink-core-id-source-test PRIVATE
      "LINKER:--disable-new-dtags")
  endif()
  add_test(NAME id_source_of_truth COMMAND molink-core-id-source-test)
endif()

# The raw-stream relay queue keeps video inside its share and leaves room for
# one file chunk and control traffic; a refused video frame must not close the
# link. Real loopback TCP relay endpoint, no browser.
if(MOLINK_BUILD_CORE AND OpenSSL_FOUND)
  add_executable(molink-core-relay-stream-backlog-test
    tests/relay_stream_backlog_test.cpp
    src/transport/relay_stream_transport.cpp
    src/transport/stream_transport.cpp
    src/protocol/frame_packet.cpp
    src/diag_log.cpp
  )
  target_include_directories(molink-core-relay-stream-backlog-test PRIVATE src)
  if(UVP_UVCPP_PREFIX)
    target_include_directories(molink-core-relay-stream-backlog-test PRIVATE
      "${UVP_UVCPP_PREFIX}/include")
    target_link_directories(molink-core-relay-stream-backlog-test PRIVATE
      "${UVP_UVCPP_PREFIX}/lib")
  endif()
  target_link_libraries(molink-core-relay-stream-backlog-test PRIVATE
    ${UVP_UVCPP_TARGET} OpenSSL::SSL OpenSSL::Crypto)
  if(WIN32)
    target_link_libraries(molink-core-relay-stream-backlog-test PRIVATE ws2_32)
  endif()
  set_target_properties(molink-core-relay-stream-backlog-test PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}"
    BUILD_RPATH "${UVP_UVCPP_LIBDIR}")
  foreach(uvp_config ${CMAKE_CONFIGURATION_TYPES})
    string(TOUPPER "${uvp_config}" uvp_config_upper)
    set_target_properties(molink-core-relay-stream-backlog-test PROPERTIES
      "RUNTIME_OUTPUT_DIRECTORY_${uvp_config_upper}" "${CMAKE_BINARY_DIR}")
  endforeach()
  if(UNIX AND NOT APPLE)
    target_link_options(molink-core-relay-stream-backlog-test PRIVATE
      "LINKER:--disable-new-dtags")
  endif()
  add_test(NAME relay_stream_backlog
    COMMAND molink-core-relay-stream-backlog-test)
endif()

# The UDP datagram relay shares the channel split of the other relay
# transports: video fills its share of the 8 MiB queue, one 256 KiB file chunk
# and control/audio still fit beside saturated video, and control datagrams
# are paced ahead of queued video fragments. A loopback UDP endpoint answers
# the JSON handshake with relay-ready; the test fills the transport queue
# without running the event loop, then resumes it and watches the control text
# arrive ahead of the video backlog.
if(MOLINK_BUILD_CORE AND UVP_UVCPP_TARGET AND MOLINK_HAVE_UDP_RELAY)
  add_executable(molink-core-udp-relay-backlog-test
    tests/udp_relay_backlog_test.cpp
    src/transport/udp_relay_transport.cpp
    src/protocol/frame_packet.cpp
    src/util.cpp
    src/diag_log.cpp
  )
  molink_link_endpoint_text(molink-core-udp-relay-backlog-test)
  target_include_directories(molink-core-udp-relay-backlog-test PRIVATE src)
  if(UVP_UVCPP_PREFIX)
    target_include_directories(molink-core-udp-relay-backlog-test PRIVATE
      "${UVP_UVCPP_PREFIX}/include")
    target_link_directories(molink-core-udp-relay-backlog-test PRIVATE
      "${UVP_UVCPP_PREFIX}/lib")
  endif()
  target_link_libraries(molink-core-udp-relay-backlog-test PRIVATE
    ${UVP_UVCPP_TARGET})
  if(WIN32)
    target_link_libraries(molink-core-udp-relay-backlog-test PRIVATE ws2_32)
  endif()
  set_target_properties(molink-core-udp-relay-backlog-test PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}"
    BUILD_RPATH "${UVP_UVCPP_LIBDIR}")
  foreach(uvp_config ${CMAKE_CONFIGURATION_TYPES})
    string(TOUPPER "${uvp_config}" uvp_config_upper)
    set_target_properties(molink-core-udp-relay-backlog-test PROPERTIES
      "RUNTIME_OUTPUT_DIRECTORY_${uvp_config_upper}" "${CMAKE_BINARY_DIR}")
  endforeach()
  if(UNIX AND NOT APPLE)
    target_link_options(molink-core-udp-relay-backlog-test PRIVATE
      "LINKER:--disable-new-dtags")
  endif()
  add_test(NAME udp_relay_backlog
    COMMAND molink-core-udp-relay-backlog-test)
endif()

# The QUIC leg of the raw-stream relay queue shares the same channel budget as
# the TCP leg. A real loopback QUIC relay endpoint answers the handshake with
# relay-ready and then stops reading, so video has to stop at its share while a
# file chunk and control traffic still fit and a refused video frame keeps the
# link open. Exits 77 when libuvcpp has no QUIC.
if(MOLINK_BUILD_CORE AND OpenSSL_FOUND AND NOT WIN32)
  add_executable(molink-core-quic-relay-backlog-test
    tests/quic_relay_backlog_test.cpp
    src/transport/quic_relay_transport.cpp
    src/transport/stream_transport.cpp
    src/protocol/frame_packet.cpp
    src/tls_identity.cpp
    src/shutdown_flag.cpp
    src/diag_log.cpp
  )
  target_include_directories(molink-core-quic-relay-backlog-test PRIVATE src)
  target_compile_definitions(molink-core-quic-relay-backlog-test PRIVATE
    MOLINK_HAVE_OPENSSL=1)
  if(UVP_UVCPP_PREFIX)
    target_include_directories(molink-core-quic-relay-backlog-test PRIVATE
      "${UVP_UVCPP_PREFIX}/include")
    target_link_directories(molink-core-quic-relay-backlog-test PRIVATE
      "${UVP_UVCPP_PREFIX}/lib")
  endif()
  target_link_libraries(molink-core-quic-relay-backlog-test PRIVATE
    ${UVP_UVCPP_TARGET} OpenSSL::SSL OpenSSL::Crypto)
  set_target_properties(molink-core-quic-relay-backlog-test PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}"
    BUILD_RPATH "${UVP_UVCPP_LIBDIR}")
  foreach(uvp_config ${CMAKE_CONFIGURATION_TYPES})
    string(TOUPPER "${uvp_config}" uvp_config_upper)
    set_target_properties(molink-core-quic-relay-backlog-test PROPERTIES
      "RUNTIME_OUTPUT_DIRECTORY_${uvp_config_upper}" "${CMAKE_BINARY_DIR}")
  endforeach()
  if(UNIX AND NOT APPLE)
    target_link_options(molink-core-quic-relay-backlog-test PRIVATE
      "LINKER:--disable-new-dtags")
  endif()
  add_test(NAME quic_relay_backlog
    COMMAND molink-core-quic-relay-backlog-test)
  set_tests_properties(quic_relay_backlog PROPERTIES SKIP_RETURN_CODE 77)
endif()

# Slow-receiver pressure on the real relay transport: a loopback WebSocket
# server stops reading while file traffic is pushed, and the transport has to
# apply backpressure instead of growing the client's send queue.
if(MOLINK_BUILD_CORE AND OpenSSL_FOUND)
  add_executable(molink-core-relay-channel-pressure-test
    tests/relay_channel_pressure_test.cpp
    src/transport/relay_transport.cpp
    src/transport/channel_scheduler.cpp
    src/protocol/frame_packet.cpp
  )
  target_include_directories(molink-core-relay-channel-pressure-test PRIVATE src)
  if(UVP_UVCPP_PREFIX)
    target_include_directories(molink-core-relay-channel-pressure-test PRIVATE
      "${UVP_UVCPP_PREFIX}/include")
    target_link_directories(molink-core-relay-channel-pressure-test PRIVATE
      "${UVP_UVCPP_PREFIX}/lib")
  endif()
  target_link_libraries(molink-core-relay-channel-pressure-test PRIVATE
    ${UVP_UVCPP_TARGET} OpenSSL::SSL OpenSSL::Crypto)
  set_target_properties(molink-core-relay-channel-pressure-test PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}"
    BUILD_RPATH "${UVP_UVCPP_LIBDIR}")
  foreach(uvp_config ${CMAKE_CONFIGURATION_TYPES})
    string(TOUPPER "${uvp_config}" uvp_config_upper)
    set_target_properties(molink-core-relay-channel-pressure-test PROPERTIES
      "RUNTIME_OUTPUT_DIRECTORY_${uvp_config_upper}" "${CMAKE_BINARY_DIR}")
  endforeach()
  if(UNIX AND NOT APPLE)
    target_link_options(molink-core-relay-channel-pressure-test PRIVATE
      "LINKER:--disable-new-dtags")
  endif()
  add_test(NAME relay_channel_pressure
    COMMAND molink-core-relay-channel-pressure-test)
  set_tests_properties(relay_channel_pressure PROPERTIES SKIP_RETURN_CODE 77)
endif()

# Direct WebSocket writer under a stalled viewer: a real loopback ws pair
# whose client stops reading, driven through ws_transport. Video keeps its
# 256 KiB share, one 256 KiB file chunk still fits, the next is refused, and
# control/audio keep their reserve without the link closing.
if(MOLINK_BUILD_CORE AND OpenSSL_FOUND)
  add_executable(molink-core-ws-transport-backlog-test
    tests/ws_transport_backlog_test.cpp
    src/transport/ws_transport.cpp
    src/protocol/frame_packet.cpp
    src/diag_log.cpp
    src/util.cpp
  )
  molink_link_endpoint_text(molink-core-ws-transport-backlog-test)
  target_include_directories(molink-core-ws-transport-backlog-test PRIVATE src)
  if(UVP_UVCPP_PREFIX)
    target_include_directories(molink-core-ws-transport-backlog-test PRIVATE
      "${UVP_UVCPP_PREFIX}/include")
    target_link_directories(molink-core-ws-transport-backlog-test PRIVATE
      "${UVP_UVCPP_PREFIX}/lib")
  endif()
  target_link_libraries(molink-core-ws-transport-backlog-test PRIVATE
    ${UVP_UVCPP_TARGET} OpenSSL::SSL OpenSSL::Crypto)
  set_target_properties(molink-core-ws-transport-backlog-test PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}"
    BUILD_RPATH "${UVP_UVCPP_LIBDIR}")
  foreach(uvp_config ${CMAKE_CONFIGURATION_TYPES})
    string(TOUPPER "${uvp_config}" uvp_config_upper)
    set_target_properties(molink-core-ws-transport-backlog-test PROPERTIES
      "RUNTIME_OUTPUT_DIRECTORY_${uvp_config_upper}" "${CMAKE_BINARY_DIR}")
  endforeach()
  if(UNIX AND NOT APPLE)
    target_link_options(molink-core-ws-transport-backlog-test PRIVATE
      "LINKER:--disable-new-dtags")
  endif()
  add_test(NAME ws_transport_backlog
    COMMAND molink-core-ws-transport-backlog-test)
  set_tests_properties(ws_transport_backlog PROPERTIES SKIP_RETURN_CODE 77)
endif()

# h2 extended-CONNECT writer under a stalled viewer: same channel split as
# the h1 websocket writer, through a real loopback h2c WebSocket pair. Skips
# (77) on libuvcpp releases without the h2 pending_send_bytes() probe.
if(MOLINK_BUILD_CORE AND UVP_UVCPP_PREFIX AND
   EXISTS "${UVP_UVCPP_PREFIX}/include/http2/uvcpp_h2_ws_connection.h")
  add_executable(molink-core-h2-ws-backlog-test
    tests/h2_ws_backlog_test.cpp
    src/transport/h2_ws_transport.cpp
    src/protocol/frame_packet.cpp
  )
  target_include_directories(molink-core-h2-ws-backlog-test PRIVATE src)
  target_include_directories(molink-core-h2-ws-backlog-test PRIVATE
    "${UVP_UVCPP_PREFIX}/include")
  target_link_directories(molink-core-h2-ws-backlog-test PRIVATE
    "${UVP_UVCPP_PREFIX}/lib")
  target_compile_definitions(molink-core-h2-ws-backlog-test PRIVATE
    MOLINK_HAVE_H2_WS=1)
  target_link_libraries(molink-core-h2-ws-backlog-test PRIVATE
    ${UVP_UVCPP_TARGET})
  set_target_properties(molink-core-h2-ws-backlog-test PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}"
    BUILD_RPATH "${UVP_UVCPP_LIBDIR}")
  foreach(uvp_config ${CMAKE_CONFIGURATION_TYPES})
    string(TOUPPER "${uvp_config}" uvp_config_upper)
    set_target_properties(molink-core-h2-ws-backlog-test PROPERTIES
      "RUNTIME_OUTPUT_DIRECTORY_${uvp_config_upper}" "${CMAKE_BINARY_DIR}")
  endforeach()
  if(UNIX AND NOT APPLE)
    target_link_options(molink-core-h2-ws-backlog-test PRIVATE
      "LINKER:--disable-new-dtags")
  endif()
  add_test(NAME h2_ws_backlog
    COMMAND molink-core-h2-ws-backlog-test)
  set_tests_properties(h2_ws_backlog PROPERTIES SKIP_RETURN_CODE 77)
endif()

# The h2 relay transport (`h2_relay_transport`, extended CONNECT to /v1/relay)
# shares the same 640 KiB channel window as the other websocket writers: video
# fills its 256 KiB share and is dropped past it, a file chunk is refused so
# the pull loop retries it, control and audio may use the whole window. Runs
# the real transport against a loopback h2c fake relay; skips (77) on libuvcpp
# releases without the h2 pending_send_bytes() probe.
if(MOLINK_BUILD_CORE AND UVP_UVCPP_PREFIX AND
   EXISTS "${UVP_UVCPP_PREFIX}/include/http2/uvcpp_h2_ws_connection.h")
  add_executable(molink-core-h2-relay-backlog-test
    tests/h2_relay_backlog_test.cpp
    src/transport/h2_relay_transport.cpp
    src/protocol/frame_packet.cpp
  )
  target_include_directories(molink-core-h2-relay-backlog-test PRIVATE src)
  target_include_directories(molink-core-h2-relay-backlog-test PRIVATE
    "${UVP_UVCPP_PREFIX}/include")
  target_link_directories(molink-core-h2-relay-backlog-test PRIVATE
    "${UVP_UVCPP_PREFIX}/lib")
  target_compile_definitions(molink-core-h2-relay-backlog-test PRIVATE
    MOLINK_HAVE_H2_WS=1)
  target_link_libraries(molink-core-h2-relay-backlog-test PRIVATE
    ${UVP_UVCPP_TARGET})
  set_target_properties(molink-core-h2-relay-backlog-test PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}"
    BUILD_RPATH "${UVP_UVCPP_LIBDIR}")
  foreach(uvp_config ${CMAKE_CONFIGURATION_TYPES})
    string(TOUPPER "${uvp_config}" uvp_config_upper)
    set_target_properties(molink-core-h2-relay-backlog-test PROPERTIES
      "RUNTIME_OUTPUT_DIRECTORY_${uvp_config_upper}" "${CMAKE_BINARY_DIR}")
  endforeach()
  if(UNIX AND NOT APPLE)
    target_link_options(molink-core-h2-relay-backlog-test PRIVATE
      "LINKER:--disable-new-dtags")
  endif()
  add_test(NAME h2_relay_backlog
    COMMAND molink-core-h2-relay-backlog-test)
  set_tests_properties(h2_relay_backlog PROPERTIES SKIP_RETURN_CODE 77)
endif()

# The h3 relay transport (`h3_relay_transport`, RFC 9220 extended CONNECT to
# /v1/relay) shares the same 640 KiB channel window as the other websocket
# writers: video fills its 256 KiB share and is dropped past it, a file chunk
# is refused so the pull loop retries it, control and audio may use the whole
# window. Runs the real transport against a loopback h3 WebSocket relay; skips
# (77) on libuvcpp releases without the h3 pending_send_bytes() probe.
if(MOLINK_BUILD_CORE AND UVP_UVCPP_PREFIX AND OpenSSL_FOUND AND
   EXISTS "${UVP_UVCPP_PREFIX}/include/http3/uvcpp_h3_ws_connection.h" AND
   EXISTS "${UVP_UVCPP_PREFIX}/include/http3/uvcpp_h3_ws_server.h")
  add_executable(molink-core-h3-relay-backlog-test
    tests/h3_relay_backlog_test.cpp
    src/transport/h3_relay_transport.cpp
    src/protocol/frame_packet.cpp
    src/tls_identity.cpp
  )
  target_include_directories(molink-core-h3-relay-backlog-test PRIVATE src)
  target_include_directories(molink-core-h3-relay-backlog-test PRIVATE
    "${UVP_UVCPP_PREFIX}/include")
  target_link_directories(molink-core-h3-relay-backlog-test PRIVATE
    "${UVP_UVCPP_PREFIX}/lib")
  target_compile_definitions(molink-core-h3-relay-backlog-test PRIVATE
    MOLINK_HAVE_H3_WS=1
    MOLINK_HAVE_OPENSSL=1)
  target_link_libraries(molink-core-h3-relay-backlog-test PRIVATE
    ${UVP_UVCPP_TARGET} OpenSSL::SSL OpenSSL::Crypto)
  set_target_properties(molink-core-h3-relay-backlog-test PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}"
    BUILD_RPATH "${UVP_UVCPP_LIBDIR}")
  foreach(uvp_config ${CMAKE_CONFIGURATION_TYPES})
    string(TOUPPER "${uvp_config}" uvp_config_upper)
    set_target_properties(molink-core-h3-relay-backlog-test PROPERTIES
      "RUNTIME_OUTPUT_DIRECTORY_${uvp_config_upper}" "${CMAKE_BINARY_DIR}")
  endforeach()
  if(UNIX AND NOT APPLE)
    target_link_options(molink-core-h3-relay-backlog-test PRIVATE
      "LINKER:--disable-new-dtags")
  endif()
  add_test(NAME h3_relay_backlog
    COMMAND molink-core-h3-relay-backlog-test)
  set_tests_properties(h3_relay_backlog PROPERTIES SKIP_RETURN_CODE 77)

  # The direct HTTP/3 WebSocket adapter (`h3_ws_transport`, RFC 9220 extended
  # CONNECT served by the h3 WebSocket listener) shares the same channel
  # window and reports control backlog through the ws_control_ledger. Runs the
  # real adapter against a loopback h3 WebSocket viewer; skips (77) on
  # libuvcpp releases without the h3 pending_send_bytes() probe.
  add_executable(molink-core-h3-ws-backlog-test
    tests/h3_ws_backlog_test.cpp
    src/transport/h3_ws_transport.cpp
    src/protocol/frame_packet.cpp
    src/tls_identity.cpp
  )
  target_include_directories(molink-core-h3-ws-backlog-test PRIVATE src)
  target_include_directories(molink-core-h3-ws-backlog-test PRIVATE
    "${UVP_UVCPP_PREFIX}/include")
  target_link_directories(molink-core-h3-ws-backlog-test PRIVATE
    "${UVP_UVCPP_PREFIX}/lib")
  target_compile_definitions(molink-core-h3-ws-backlog-test PRIVATE
    MOLINK_HAVE_H3_WS=1
    MOLINK_HAVE_OPENSSL=1)
  target_link_libraries(molink-core-h3-ws-backlog-test PRIVATE
    ${UVP_UVCPP_TARGET} OpenSSL::SSL OpenSSL::Crypto)
  set_target_properties(molink-core-h3-ws-backlog-test PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}"
    BUILD_RPATH "${UVP_UVCPP_LIBDIR}")
  foreach(uvp_config ${CMAKE_CONFIGURATION_TYPES})
    string(TOUPPER "${uvp_config}" uvp_config_upper)
    set_target_properties(molink-core-h3-ws-backlog-test PROPERTIES
      "RUNTIME_OUTPUT_DIRECTORY_${uvp_config_upper}" "${CMAKE_BINARY_DIR}")
  endforeach()
  if(UNIX AND NOT APPLE)
    target_link_options(molink-core-h3-ws-backlog-test PRIVATE
      "LINKER:--disable-new-dtags")
  endif()
  add_test(NAME h3_ws_backlog
    COMMAND molink-core-h3-ws-backlog-test)
  set_tests_properties(h3_ws_backlog PROPERTIES SKIP_RETURN_CODE 77)
endif()

# Framework-side extended-CONNECT writer under a stalled viewer: the host
# wraps uvcpp_web_app::websocket_connect() sessions in web_ws_transport, and
# that adapter now shares the same channel window as the h1/h2/h3 connection
# writers. Skips (77) on libuvcpp releases without the session-level
# pending_send_bytes() probe.
if(MOLINK_BUILD_CORE AND UVP_UVCPP_PREFIX AND
   EXISTS "${UVP_UVCPP_PREFIX}/include/http2/uvcpp_h2_ws_connection.h" AND
   EXISTS "${UVP_UVCPP_PREFIX}/include/webapp/uvcpp_web_ws.h")
  add_executable(molink-core-web-ws-backlog-test
    tests/web_ws_backlog_test.cpp
    src/transport/web_ws_transport.cpp
    src/protocol/frame_packet.cpp
  )
  target_include_directories(molink-core-web-ws-backlog-test PRIVATE src)
  target_include_directories(molink-core-web-ws-backlog-test PRIVATE
    "${UVP_UVCPP_PREFIX}/include")
  target_link_directories(molink-core-web-ws-backlog-test PRIVATE
    "${UVP_UVCPP_PREFIX}/lib")
  target_compile_definitions(molink-core-web-ws-backlog-test PRIVATE
    MOLINK_HAVE_H2_WS=1)
  target_link_libraries(molink-core-web-ws-backlog-test PRIVATE
    ${UVP_UVCPP_TARGET})
  set_target_properties(molink-core-web-ws-backlog-test PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}"
    BUILD_RPATH "${UVP_UVCPP_LIBDIR}")
  foreach(uvp_config ${CMAKE_CONFIGURATION_TYPES})
    string(TOUPPER "${uvp_config}" uvp_config_upper)
    set_target_properties(molink-core-web-ws-backlog-test PROPERTIES
      "RUNTIME_OUTPUT_DIRECTORY_${uvp_config_upper}" "${CMAKE_BINARY_DIR}")
  endforeach()
  if(UNIX AND NOT APPLE)
    target_link_options(molink-core-web-ws-backlog-test PRIVATE
      "LINKER:--disable-new-dtags")
  endif()
  add_test(NAME web_ws_backlog
    COMMAND molink-core-web-ws-backlog-test)
  set_tests_properties(web_ws_backlog PROPERTIES SKIP_RETURN_CODE 77)
endif()

# Relay endpoint fallback is pure sequencing; it links libuvcpp only because
# the ladder owns the per-attempt timer.
if(MOLINK_BUILD_CORE)
  add_executable(molink-core-relay-ladder-test
    tests/relay_ladder_test.cpp
    src/protocol/frame_packet.cpp
    src/transport/relay_ladder.cpp
  )
  target_include_directories(molink-core-relay-ladder-test PRIVATE src)
  if(UVP_UVCPP_PREFIX)
    target_include_directories(molink-core-relay-ladder-test PRIVATE
      "${UVP_UVCPP_PREFIX}/include")
    target_link_directories(molink-core-relay-ladder-test PRIVATE
      "${UVP_UVCPP_PREFIX}/lib")
  endif()
  target_link_libraries(molink-core-relay-ladder-test PRIVATE
    ${UVP_UVCPP_TARGET})
  set_target_properties(molink-core-relay-ladder-test PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}"
    BUILD_RPATH "${UVP_UVCPP_LIBDIR}")
  foreach(uvp_config ${CMAKE_CONFIGURATION_TYPES})
    string(TOUPPER "${uvp_config}" uvp_config_upper)
    set_target_properties(molink-core-relay-ladder-test PROPERTIES
      "RUNTIME_OUTPUT_DIRECTORY_${uvp_config_upper}" "${CMAKE_BINARY_DIR}")
  endforeach()
  if(UNIX AND NOT APPLE)
    target_link_options(molink-core-relay-ladder-test PRIVATE
      "LINKER:--disable-new-dtags")
  endif()
  add_test(NAME relay_ladder COMMAND molink-core-relay-ladder-test)
endif()

# Relay endpoint ordering and the host's QUIC advertisement are pure helpers
# shared by p2p_manager and /api/transports. p2p_manager.h pulls in the
# transport headers (ice_agent.h needs libjuice), so the test takes both the
# libuvcpp and libjuice include paths but runs no networking.
if(MOLINK_BUILD_CORE)
  add_executable(molink-core-p2p-relay-order-test
    tests/p2p_relay_order_test.cpp
  )
  target_include_directories(molink-core-p2p-relay-order-test PRIVATE src)
  if(UVP_UVCPP_PREFIX)
    target_include_directories(molink-core-p2p-relay-order-test PRIVATE
      "${UVP_UVCPP_PREFIX}/include")
  endif()
  # p2p_manager.h includes ice_agent.h, which needs libjuice's headers.
  target_link_libraries(molink-core-p2p-relay-order-test PRIVATE
    ${MOLINK_LIBJUICE_TARGET})
  set_target_properties(molink-core-p2p-relay-order-test PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
  foreach(uvp_config ${CMAKE_CONFIGURATION_TYPES})
    string(TOUPPER "${uvp_config}" uvp_config_upper)
    set_target_properties(molink-core-p2p-relay-order-test PROPERTIES
      "RUNTIME_OUTPUT_DIRECTORY_${uvp_config_upper}" "${CMAKE_BINARY_DIR}")
  endforeach()
  add_test(NAME p2p_relay_order COMMAND molink-core-p2p-relay-order-test)
endif()

# The ICE agent's socket is dual-stack: one port carries IPv4 and IPv6 host
# candidates, an IPv4 peer is reached through the IPv4-mapped form, and a v6
# pair connects without STUN. The test runs real libjuice agents between them
# so the candidate list and the completed pair are observed, not assumed.
if(MOLINK_BUILD_CORE)
  add_executable(molink-core-ice-agent-test
    tests/ice_agent_test.cpp
    src/p2p/ice_agent.cpp
    src/net/endpoint.cpp
    src/platform/net_addresses.cpp
  )
  target_include_directories(molink-core-ice-agent-test PRIVATE src)
  if(UVP_UVCPP_PREFIX)
    target_include_directories(molink-core-ice-agent-test PRIVATE
      "${UVP_UVCPP_PREFIX}/include")
  endif()
  target_link_libraries(molink-core-ice-agent-test PRIVATE
    ${UVP_UVCPP_TARGET} ${MOLINK_LIBJUICE_TARGET})
  if(WIN32)
    # The test drives the socket helpers in platform/socket.h directly.
    target_link_libraries(molink-core-ice-agent-test PRIVATE ws2_32 iphlpapi)
  endif()
  set_target_properties(molink-core-ice-agent-test PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}"
    BUILD_RPATH "${UVP_UVCPP_LIBDIR}")
  foreach(uvp_config ${CMAKE_CONFIGURATION_TYPES})
    string(TOUPPER "${uvp_config}" uvp_config_upper)
    set_target_properties(molink-core-ice-agent-test PROPERTIES
      "RUNTIME_OUTPUT_DIRECTORY_${uvp_config_upper}" "${CMAKE_BINARY_DIR}")
  endforeach()
  if(UNIX AND NOT APPLE)
    target_link_options(molink-core-ice-agent-test PRIVATE
      "LINKER:--disable-new-dtags")
  endif()
  add_test(NAME ice_agent COMMAND molink-core-ice-agent-test)
endif()

# The ICE (P2P) session transport shares the channel split of the other
# writers: video fills its share of the 8 MiB window, one 256 KiB file chunk
# and control/audio still fit beside saturated video, and a refused video
# frame is counted as a drop without closing the link. Two real libjuice
# agents connect over the host's IPv4 addresses, the sender is wrapped in a
# juice_transport, the loop stops while the socket queue fills, then resumes.
if(MOLINK_BUILD_CORE)
  add_executable(molink-core-juice-transport-backlog-test
    tests/juice_transport_backlog_test.cpp
    src/transport/juice_transport.cpp
    src/p2p/ice_agent.cpp
    src/net/endpoint.cpp
    src/platform/net_addresses.cpp
    src/protocol/frame_packet.cpp
  )
  target_include_directories(molink-core-juice-transport-backlog-test
    PRIVATE src)
  if(UVP_UVCPP_PREFIX)
    target_include_directories(molink-core-juice-transport-backlog-test
      PRIVATE "${UVP_UVCPP_PREFIX}/include")
  endif()
  target_link_libraries(molink-core-juice-transport-backlog-test PRIVATE
    ${UVP_UVCPP_TARGET} ${MOLINK_LIBJUICE_TARGET})
  if(WIN32)
    target_link_libraries(molink-core-juice-transport-backlog-test PRIVATE
      ws2_32 iphlpapi)
  endif()
  set_target_properties(molink-core-juice-transport-backlog-test PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}"
    BUILD_RPATH "${UVP_UVCPP_LIBDIR}")
  foreach(uvp_config ${CMAKE_CONFIGURATION_TYPES})
    string(TOUPPER "${uvp_config}" uvp_config_upper)
    set_target_properties(molink-core-juice-transport-backlog-test PROPERTIES
      "RUNTIME_OUTPUT_DIRECTORY_${uvp_config_upper}" "${CMAKE_BINARY_DIR}")
  endforeach()
  if(UNIX AND NOT APPLE)
    target_link_options(molink-core-juice-transport-backlog-test PRIVATE
      "LINKER:--disable-new-dtags")
  endif()
  add_test(NAME juice_transport_backlog
    COMMAND molink-core-juice-transport-backlog-test)
  set_tests_properties(juice_transport_backlog PROPERTIES SKIP_RETURN_CODE 77)
endif()

if (MSVC)
  # MSVC reads a source without a BOM in the system code page. On a Chinese
  # Windows install that is GBK (936), so a UTF-8 source with Chinese comments
  # or string literals is decoded as GBK and fails to compile. /utf-8 tells the
  # compiler both charsets are UTF-8.
  if(MOLINK_BUILD_CORE)
    target_compile_options(molink-core PRIVATE /W4 /permissive- /utf-8)
  endif()
  target_compile_options(molink-core-protocol-test PRIVATE /W4 /permissive- /utf-8)
  target_compile_options(molink-core-dirty-rects-test PRIVATE /W4 /permissive- /utf-8)
  if(TARGET molink-core-display-layout-test)
    target_compile_options(molink-core-display-layout-test PRIVATE
      /W4 /permissive- /utf-8)
  endif()
  if(TARGET molink-core-quic-loopback-test)
    target_compile_options(molink-core-quic-loopback-test PRIVATE
      /W4 /permissive- /utf-8)
  endif()
  if(TARGET molink-core-relay-ladder-test)
    target_compile_options(molink-core-relay-ladder-test PRIVATE
      /W4 /permissive- /utf-8)
  endif()
  if(TARGET molink-core-av1-test)
    target_compile_options(molink-core-av1-test PRIVATE /W4 /permissive- /utf-8)
  endif()
  if(TARGET molink-core-av1-frame-test)
    target_compile_options(molink-core-av1-frame-test PRIVATE
      /W4 /permissive- /utf-8)
  endif()
  if(TARGET molink-core-frame-encode-av1-test)
    target_compile_options(molink-core-frame-encode-av1-test PRIVATE
      /W4 /permissive- /utf-8)
  endif()
else()
  if(MOLINK_BUILD_CORE)
    target_compile_options(molink-core PRIVATE -Wall -Wextra -Wpedantic)
  endif()
  target_compile_options(molink-core-protocol-test PRIVATE -Wall -Wextra -Wpedantic)
  target_compile_options(molink-core-dirty-rects-test PRIVATE -Wall -Wextra -Wpedantic)
  if(TARGET molink-core-display-layout-test)
    target_compile_options(molink-core-display-layout-test PRIVATE
      -Wall -Wextra -Wpedantic)
  endif()
  if(TARGET molink-core-quic-loopback-test)
    target_compile_options(molink-core-quic-loopback-test PRIVATE
      -Wall -Wextra -Wpedantic)
  endif()
  if(TARGET molink-core-relay-ladder-test)
    target_compile_options(molink-core-relay-ladder-test PRIVATE
      -Wall -Wextra -Wpedantic)
  endif()
  if(TARGET molink-core-av1-test)
    target_compile_options(molink-core-av1-test PRIVATE -Wall -Wextra -Wpedantic)
  endif()
  if(TARGET molink-core-av1-frame-test)
    target_compile_options(molink-core-av1-frame-test PRIVATE
      -Wall -Wextra -Wpedantic)
  endif()
  if(TARGET molink-core-frame-encode-av1-test)
    target_compile_options(molink-core-frame-encode-av1-test PRIVATE
      -Wall -Wextra -Wpedantic)
  endif()
endif()
