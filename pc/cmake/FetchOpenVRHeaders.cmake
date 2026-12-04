# Resolve Valve OpenVR SDK v2.12.14 headers and LICENSE.
# Priority:
#   1. Explicit PIB_OPENVR_DIR cache/env var (offline local checkout)
#   2. OPENVR_ROOT env var (offline local checkout)
#   3. Auto-download only the 3 pinned files (headers/openvr_capi.h,
#      headers/openvr_driver.h, LICENSE) with strict SHA-256 verification.

set(PIB_OPENVR_PINNED_COMMIT "91825305130f446f82054c1ec3d416321ace0072")
set(PIB_OPENVR_PINNED_VERSION "2.12.14")

function(pib_resolve_openvr out_dir_var)
    set(_dir "${PIB_OPENVR_DIR}")
    set(_explicit OFF)
    if(_dir)
        set(_explicit ON)
    elseif(DEFINED ENV{PIB_OPENVR_DIR} AND NOT "$ENV{PIB_OPENVR_DIR}" STREQUAL "")
        set(_dir "$ENV{PIB_OPENVR_DIR}")
        set(_explicit ON)
    elseif(DEFINED ENV{OPENVR_ROOT} AND NOT "$ENV{OPENVR_ROOT}" STREQUAL "")
        set(_dir "$ENV{OPENVR_ROOT}")
    endif()

    if(_dir)
        if(EXISTS "${_dir}/headers/openvr_capi.h"
           AND EXISTS "${_dir}/headers/openvr_driver.h"
           AND EXISTS "${_dir}/LICENSE")
            message(STATUS "Using local OpenVR headers from: ${_dir}")
            set(${out_dir_var} "${_dir}" PARENT_SCOPE)
            return()
        elseif(_explicit)
            message(FATAL_ERROR
                "Explicit PIB_OPENVR_DIR='${_dir}' is missing required OpenVR files "
                "(headers/openvr_capi.h, headers/openvr_driver.h, LICENSE).")
        else()
            message(STATUS "OPENVR_ROOT='${_dir}' is incomplete; falling back to pinned OpenVR v${PIB_OPENVR_PINNED_VERSION} header fetch.")
        endif()
    endif()

    set(_cache_dir "${CMAKE_BINARY_DIR}/_deps/openvr-${PIB_OPENVR_PINNED_VERSION}")
    set(_base_url "https://raw.githubusercontent.com/ValveSoftware/openvr/${PIB_OPENVR_PINNED_COMMIT}")

    set(_files
        "headers/openvr_capi.h|d58a2b149e434b2b8ee25cb4253ca6157feed8092f621e78ecfed6846d35d3e4"
        "headers/openvr_driver.h|2e3425f0db51c9918092f1e9eb59aad9da662d3f9d404ef66030c89b0d82e6ef"
        "LICENSE|f56ff606104d4ef18e617921a75c73ad73b5a1a1d70c69590c29de16919e04ad"
    )

    foreach(_entry IN LISTS _files)
        string(REPLACE "|" ";" _parts "${_entry}")
        list(GET _parts 0 _rel)
        list(GET _parts 1 _expected_sha)
        set(_dst "${_cache_dir}/${_rel}")
        set(_need_download ON)
        if(EXISTS "${_dst}")
            file(SHA256 "${_dst}" _actual_sha)
            if(_actual_sha STREQUAL "${_expected_sha}")
                set(_need_download OFF)
            endif()
        endif()
        if(_need_download)
            get_filename_component(_dst_parent "${_dst}" DIRECTORY)
            file(MAKE_DIRECTORY "${_dst_parent}")
            message(STATUS "Fetching pinned OpenVR v${PIB_OPENVR_PINNED_VERSION} file: ${_rel}")
            file(DOWNLOAD
                "${_base_url}/${_rel}"
                "${_dst}"
                EXPECTED_HASH "SHA256=${_expected_sha}"
                TLS_VERIFY ON
                STATUS _dl_status
            )
            list(GET _dl_status 0 _dl_code)
            if(NOT _dl_code EQUAL 0)
                list(GET _dl_status 1 _dl_msg)
                file(REMOVE "${_dst}")
                message(FATAL_ERROR
                    "Failed to fetch OpenVR '${_rel}' (code ${_dl_code}: ${_dl_msg}). "
                    "Set PIB_OPENVR_DIR or OPENVR_ROOT for offline builds.")
            endif()
        endif()
    endforeach()

    set(${out_dir_var} "${_cache_dir}" PARENT_SCOPE)
endfunction()
