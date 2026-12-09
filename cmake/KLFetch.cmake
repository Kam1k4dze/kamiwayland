# Hash-pinned fetching with a shared archive cache, plus third-party notices.
# Vendored verbatim into every project that uses it.
#
# Projects can include several vendored copies during one configure. Among
# copies that use this guard, the highest version supplies the functions.
# An unguarded copy included later can redefine them. Notice generation is
# optional so existing projects can continue to call kl_fetch() on its own.
#
# Version history:
#   1  kl_fetch(<name> <url> <sha256> [FetchContent_Declare options…])
#   2  + include guard; kl_license()/kl_write_notices(), with target coverage
#      derived from SOURCE_DIR
#   3  + KL_DEPS_DOWNLOAD_CACHE environment override
#
# Bump _KL_FETCH_VERSION when changing this, and re-vendor everywhere.

set(_KL_FETCH_VERSION 3)

get_property(_kl_loaded GLOBAL PROPERTY _KL_FETCH_LOADED_VERSION)
if (_kl_loaded AND NOT _kl_loaded LESS _KL_FETCH_VERSION)
    return() # an equal or newer copy is already in effect
endif ()
set_property(GLOBAL PROPERTY _KL_FETCH_LOADED_VERSION ${_KL_FETCH_VERSION})

include(FetchContent)

# An environment override wins over cached -D values, including old project
# defaults, so one user-wide setting also applies to existing build trees.
if (DEFINED ENV{KL_DEPS_DOWNLOAD_CACHE} AND NOT "$ENV{KL_DEPS_DOWNLOAD_CACHE}" STREQUAL "")
    if (NOT IS_ABSOLUTE "$ENV{KL_DEPS_DOWNLOAD_CACHE}")
        message(FATAL_ERROR "KL_DEPS_DOWNLOAD_CACHE environment variable must be an absolute path")
    endif ()
    set(KL_DEPS_DOWNLOAD_CACHE "$ENV{KL_DEPS_DOWNLOAD_CACHE}" CACHE PATH
            "Shared cache for downloaded dependency archives" FORCE)
    set(KL_DEPS_DOWNLOAD_CACHE "$ENV{KL_DEPS_DOWNLOAD_CACHE}")
else ()
    set(KL_DEPS_DOWNLOAD_CACHE "${CMAKE_SOURCE_DIR}/.deps"
            CACHE PATH "Shared cache for downloaded dependency archives")
endif ()

set(KL_LOCAL_DEPS "" CACHE PATH
        "Directory with pre-downloaded archives for offline builds")

file(MAKE_DIRECTORY "${KL_DEPS_DOWNLOAD_CACHE}")

# Internal: extract full extension (.tar.gz, .tar.xz, .zip, …)
function(_kl_ext url out)
    if (url MATCHES "\\.(tar\\.[a-zA-Z0-9]+)$")
        set(${out} ".${CMAKE_MATCH_1}" PARENT_SCOPE)
    else ()
        cmake_path(GET url EXTENSION LAST_ONLY _e)
        set(${out} "${_e}" PARENT_SCOPE)
    endif ()
endfunction()

# ── kl_fetch(<name> <url> <sha256> [FetchContent_Declare options…]) ──────────
#
# Resolves an archive and declares it as a local file:// URL so FetchContent
# never hits the network on repeat configures.
#
# Resolution order:
#   1. KL_LOCAL_DEPS/<url-basename>   — vendor-supplied, used as-is
#   2. KL_DEPS_DOWNLOAD_CACHE/<name>-<12-char-hash><ext>  — shared download cache
#
# Licensing lives in kl_license(), not here.
function(kl_fetch name url sha256)
    if (NOT name OR NOT url OR NOT sha256)
        message(FATAL_ERROR "kl_fetch: name, url, and sha256 are all required")
    endif ()

    _kl_ext("${url}" _ext)
    cmake_path(GET url FILENAME _url_fname)

    if (KL_LOCAL_DEPS AND EXISTS "${KL_LOCAL_DEPS}/${_url_fname}")
        set(_archive "${KL_LOCAL_DEPS}/${_url_fname}")

    else ()
        string(SUBSTRING "${sha256}" 0 12 _hash_prefix)
        set(_archive "${KL_DEPS_DOWNLOAD_CACHE}/${name}-${_hash_prefix}${_ext}")

        file(LOCK "${_archive}.lock" TIMEOUT 300)

        if (EXISTS "${_archive}")
            file(SHA256 "${_archive}" _cached_hash)
            if (NOT _cached_hash STREQUAL "${sha256}")
                message(WARNING "kl_fetch: hash mismatch for cached ${name}, re-downloading")
                file(REMOVE "${_archive}")
            endif ()
        endif ()

        if (NOT EXISTS "${_archive}")
            message(STATUS "kl_fetch: downloading ${name}")
            message(STATUS "  url:  ${url}")
            message(STATUS "  dest: ${_archive}")
            file(DOWNLOAD "${url}" "${_archive}"
                    EXPECTED_HASH "SHA256=${sha256}"
                    SHOW_PROGRESS
                    STATUS _status
                    LOG _log
            )
            list(GET _status 0 _code)
            if (NOT _code EQUAL 0)
                file(REMOVE "${_archive}")
                file(LOCK "${_archive}.lock" RELEASE)
                message(FATAL_ERROR "kl_fetch: download failed for ${name}:\n${_log}")
            endif ()
        endif ()

        file(LOCK "${_archive}.lock" RELEASE)
    endif ()

    FetchContent_Declare(${name}
            URL "file://${_archive}"
            URL_HASH "SHA256=${sha256}"
            DOWNLOAD_EXTRACT_TIMESTAMP TRUE
            ${ARGN}
    )
endfunction()


# ── Third-party notices ──────────────────────────────────────────────────────
#
# A notice attaches to a fetch; which targets it covers is derived, since
# FetchContent add_subdirectory()s each dependency from <name>_SOURCE_DIR and
# every target defined there has a SOURCE_DIR under it. Longest matching prefix
# wins, so a project vendored inside another (plutovg in lunasvg, TF-PSA-Crypto
# in Mbed TLS) picks up its own notice with nothing said about it.
#
# Records are "<scope-dir>|<kind>|<path>|<display>|<targets>", one list element
# each. ';' is encoded, not forbidden: display names are prose.
function(_kl_record scope kind path display targets)
    string(REPLACE ";" "@KL_SEMI@" display "${display}")
    string(REPLACE ";" "@KL_SEMI@" targets "${targets}")
    set_property(GLOBAL APPEND PROPERTY KL_NOTICES
            "${scope}|${kind}|${path}|${display}|${targets}")
endfunction()

# ── kl_license(NAME <display>
#               {FILE <path> | XML_COPYRIGHT <path>}
#               [FETCH <fetch-name> [SUBDIR <dir>]]
#               [TARGETS <target>…]) ──────────────────────────────────────────
#
# FETCH   <path> is relative to that fetch's source dir; covers every target
#         defined under it. SUBDIR narrows to one subtree.
# TARGETS additional targets, for what no source dir reaches: IMPORTED targets,
#         #embed'd assets, libraries the toolchain links by raw path.
function(kl_license)
    cmake_parse_arguments(PARSE_ARGV 0 L "" "NAME;FILE;XML_COPYRIGHT;FETCH;SUBDIR" "TARGETS")
    if (NOT L_NAME)
        message(FATAL_ERROR "kl_license: NAME is required")
    elseif (L_FILE AND L_XML_COPYRIGHT)
        message(FATAL_ERROR "kl_license(${L_NAME}): FILE and XML_COPYRIGHT are mutually exclusive")
    elseif (NOT L_FILE AND NOT L_XML_COPYRIGHT)
        message(FATAL_ERROR "kl_license(${L_NAME}): one of FILE or XML_COPYRIGHT is required")
    elseif (L_SUBDIR AND NOT L_FETCH)
        message(FATAL_ERROR "kl_license(${L_NAME}): SUBDIR only means something with FETCH")
    elseif (NOT L_FETCH AND NOT L_TARGETS)
        message(FATAL_ERROR "kl_license(${L_NAME}): needs FETCH, TARGETS, or both — "
                "a notice with no way to reach a target could never be emitted")
    endif ()

    set(_scope "")
    if (L_FETCH)
        FetchContent_GetProperties(${L_FETCH} SOURCE_DIR _src)
        if (NOT _src)
            message(FATAL_ERROR "kl_license(${L_NAME}): '${L_FETCH}' has no source dir yet — "
                    "call this after FetchContent_MakeAvailable(${L_FETCH})")
        endif ()
        set(_scope "${_src}")
        if (L_SUBDIR)
            cmake_path(APPEND _scope "${L_SUBDIR}")
        endif ()
    endif ()

    if (L_FILE)
        set(_kind FILE)
        set(_path "${L_FILE}")
    else ()
        set(_kind XML)
        set(_path "${L_XML_COPYRIGHT}")
    endif ()
    cmake_path(IS_ABSOLUTE _path _abs)
    if (NOT _abs)
        if (L_FETCH)
            cmake_path(APPEND _base "${_src}" "${_path}" OUTPUT_VARIABLE _path)
        else ()
            set(_path "${CMAKE_CURRENT_SOURCE_DIR}/${_path}")
        endif ()
    endif ()

    _kl_record("${_scope}" "${_kind}" "${_path}" "${L_NAME}" "${L_TARGETS}")
endfunction()

# Targets covered by your own licence; kl_write_notices() will not demand a
# third-party notice for them. They may still carry one for embedded assets.
function(kl_first_party)
    set_property(GLOBAL APPEND PROPERTY KL_FIRST_PARTY ${ARGN})
endfunction()

# Transitive link closure, resolving ALIAS targets and dropping non-targets
# (raw paths, -l flags).
function(_kl_closure tgt out unresolved_out)
    set(_seen "")
    set(_unresolved "")
    set(_stack "${tgt}")
    while (_stack)
        list(POP_FRONT _stack _t)
        if (NOT TARGET "${_t}")
            continue()
        endif ()
        get_target_property(_alias "${_t}" ALIASED_TARGET)
        if (_alias)
            list(APPEND _stack "${_alias}")
            continue()
        endif ()
        if ("${_t}" IN_LIST _seen)
            continue()
        endif ()
        list(APPEND _seen "${_t}")
        foreach (_prop LINK_LIBRARIES INTERFACE_LINK_LIBRARIES)
            get_target_property(_libs "${_t}" ${_prop})
            if (NOT _libs)
                continue()
            endif ()
            foreach (_l IN LISTS _libs)
                _kl_reduce_genex("${_l}" _l)
                if (_l STREQUAL "")
                    continue()
                elseif (_l MATCHES "\$<")
                    # Never drop quietly: a dep reached only through an
                    # unevaluable expression would vanish from the notices.
                    list(APPEND _unresolved "${_t}: ${_l}")
                else ()
                    list(APPEND _stack "${_l}")
                endif ()
            endforeach ()
        endforeach ()
    endwhile ()
    set(${out} "${_seen}" PARENT_SCOPE)
    set(${unresolved_out} "${_unresolved}" PARENT_SCOPE)
endfunction()

# `${}` variables are already substituted by the time a property holds them, so
# the common shape -- $<$<BOOL:1>:Foo::bar>, which httplib uses for its optional
# TLS backends -- is constant here. Anything deferred to generate time is left
# for the caller to report.
function(_kl_reduce_genex in out)
    set(_v "${in}")
    foreach (_pass RANGE 8)
        set(_before "${_v}")
        string(REGEX REPLACE "\\$<LINK_ONLY:([^<>]*)>" "\\1" _v "${_v}")
        string(REGEX REPLACE "\\$<BOOL:(0|OFF|FALSE|N|NO|IGNORE|NOTFOUND|)>" "0" _v "${_v}")
        string(REGEX REPLACE "\\$<BOOL:[^<>]+>" "1" _v "${_v}")
        string(REGEX REPLACE "\\$<PLATFORM_ID:${CMAKE_SYSTEM_NAME}>" "1" _v "${_v}")
        string(REGEX REPLACE "\\$<PLATFORM_ID:[^<>]*>" "0" _v "${_v}")
        string(REGEX REPLACE "\\$<NOT:0>" "1" _v "${_v}")
        string(REGEX REPLACE "\\$<NOT:1>" "0" _v "${_v}")
        string(REGEX REPLACE "\\$<AND:[01](,[01])*0(,[01])*>" "0" _v "${_v}")
        string(REGEX REPLACE "\\$<AND:1(,1)*>" "1" _v "${_v}")
        string(REGEX REPLACE "\\$<OR:[01](,[01])*1(,[01])*>" "1" _v "${_v}")
        string(REGEX REPLACE "\\$<OR:0(,0)*>" "0" _v "${_v}")
        string(REGEX REPLACE "\\$<0:[^<>]*>" "" _v "${_v}")
        string(REGEX REPLACE "\\$<1:([^<>]*)>" "\\1" _v "${_v}")
        if (_v STREQUAL _before)
            break()
        endif ()
    endforeach ()
    string(STRIP "${_v}" _v)
    set(${out} "${_v}" PARENT_SCOPE)
endfunction()

# Fails loudly: a silently empty notice is worse than no notice file.
function(_kl_notice_text kind path display out)
    if (NOT EXISTS "${path}")
        message(FATAL_ERROR "kl_write_notices: no licence text for '${display}' at ${path}")
    endif ()
    file(READ "${path}" _txt)

    if (kind STREQUAL "XML")
        string(REGEX MATCH "<copyright>(.*)</copyright>" _m "${_txt}")
        if (NOT CMAKE_MATCH_1)
            message(FATAL_ERROR "kl_write_notices: no <copyright> element in ${path}")
        endif ()
        # The element is indented to sit inside the XML; strip that leading run
        # from every line so the output reads as prose.
        string(REGEX REPLACE "\n[ \t]+" "\n" _txt "${CMAKE_MATCH_1}")
    endif ()

    string(STRIP "${_txt}" _txt)
    if (_txt STREQUAL "")
        message(FATAL_ERROR "kl_write_notices: licence text for '${display}' is empty (${path})")
    endif ()
    set(${out} "${_txt}" PARENT_SCOPE)
endfunction()

# ── kl_write_notices(<output-file> FOR <target> [TITLE <t>] [ALLOW_UNDECLARED])
#
# Collects notices for CMake targets reachable through link dependencies at
# configure time. Raw library paths are skipped. Unresolved generator
# expressions produce a warning and can leave dependencies out of the report.
# Each target needs a notice or a first-party declaration unless ALLOW_UNDECLARED
# is set. Components with identical licence text share an entry.
function(kl_write_notices out)
    cmake_parse_arguments(PARSE_ARGV 1 W "ALLOW_UNDECLARED" "FOR;TITLE" "")
    if (NOT W_FOR)
        message(FATAL_ERROR "kl_write_notices: FOR <target> is required")
    elseif (NOT TARGET "${W_FOR}")
        message(FATAL_ERROR "kl_write_notices: '${W_FOR}' is not a target")
    endif ()
    if (NOT W_TITLE)
        set(W_TITLE "${W_FOR} — third-party notices")
    endif ()

    get_property(_records GLOBAL PROPERTY KL_NOTICES)
    get_property(_first_party GLOBAL PROPERTY KL_FIRST_PARTY)
    _kl_closure("${W_FOR}" _closure _unresolved)
    if (_unresolved)
        list(REMOVE_DUPLICATES _unresolved)
        list(JOIN _unresolved "\n    " _u)
        message(WARNING "kl_write_notices(${W_FOR}): link entries that could not be resolved at "
                "configure time, so anything reached only through them is missing from ${out}:\n"
                "    ${_u}")
    endif ()

    # Index once.
    set(_i 0)
    set(_scopes "")
    foreach (_r IN LISTS _records)
        string(REPLACE "|" ";" _f "${_r}")
        list(GET _f 0 _scope)
        list(GET _f 1 _kind)
        list(GET _f 2 _path)
        list(GET _f 3 _display)
        list(GET _f 4 _targets)
        string(REPLACE "@KL_SEMI@" ";" _display "${_display}")
        string(REPLACE "@KL_SEMI@" ";" _targets "${_targets}")
        set(_rec_scope_${_i} "${_scope}")
        set(_rec_kind_${_i} "${_kind}")
        set(_rec_path_${_i} "${_path}")
        set(_rec_display_${_i} "${_display}")
        set(_rec_targets_${_i} "${_targets}")
        if (_scope)
            list(APPEND _scopes "${_scope}")
        endif ()
        math(EXPR _i "${_i} + 1")
    endforeach ()
    set(_n_records ${_i})

    # Longest matching source-dir prefix, then every record at that scope.
    set(_hits "")
    set(_undeclared "")
    foreach (_t IN LISTS _closure)
        set(_matched FALSE)
        set(_best "")
        get_target_property(_imported "${_t}" IMPORTED)
        get_target_property(_tdir "${_t}" SOURCE_DIR)
        if (_tdir AND NOT _imported)
            foreach (_s IN LISTS _scopes)
                cmake_path(IS_PREFIX _s "${_tdir}" NORMALIZE _under)
                if (_under)
                    string(LENGTH "${_s}" _len)
                    string(LENGTH "${_best}" _blen)
                    if (NOT _best OR _len GREATER _blen)
                        set(_best "${_s}")
                    endif ()
                endif ()
            endforeach ()
        endif ()
        set(_j 0)
        while (_j LESS _n_records)
            if ((_best AND _rec_scope_${_j} STREQUAL _best)
                    OR ("${_t}" IN_LIST _rec_targets_${_j}))
                list(APPEND _hits ${_j})
                set(_matched TRUE)
            endif ()
            math(EXPR _j "${_j} + 1")
        endwhile ()
        if (NOT _matched AND NOT "${_t}" IN_LIST _first_party)
            list(APPEND _undeclared "${_t}")
        endif ()
    endforeach ()

    if (_undeclared AND NOT W_ALLOW_UNDECLARED)
        list(REMOVE_DUPLICATES _undeclared)
        list(JOIN _undeclared "\n    " _list)
        message(FATAL_ERROR
                "kl_write_notices(${W_FOR}): these linked targets have no licence attached:\n"
                "    ${_list}\n"
                "Attach one with kl_license(NAME … FETCH <dep>) or kl_license(NAME … TARGETS <t>), "
                "or mark them kl_first_party() if they are yours.")
    endif ()

    list(REMOVE_DUPLICATES _hits)
    list(SORT _hits COMPARE NATURAL)

    set(_order "")
    foreach (_j IN LISTS _hits)
        _kl_notice_text("${_rec_kind_${_j}}" "${_rec_path_${_j}}" "${_rec_display_${_j}}" _txt)
        string(MD5 _h "${_txt}")
        if (NOT DEFINED _text_${_h})
            set(_text_${_h} "${_txt}")
            set(_names_${_h} "")
            list(APPEND _order "${_h}")
        endif ()
        list(APPEND _names_${_h} "${_rec_display_${_j}}")
    endforeach ()

    string(LENGTH "${W_TITLE}" _title_len)
    string(REPEAT "=" ${_title_len} _underline)
    set(_rule "----------------------------------------------------------------------------")
    file(WRITE "${out}"
            "${W_TITLE}\n${_underline}\n"
            "\n"
            "This binary includes the components below. Their licence texts follow,\n"
            "reproduced verbatim; components sharing an identical text are listed\n"
            "together.\n"
            "\n")
    foreach (_h IN LISTS _order)
        file(APPEND "${out}" "${_rule}\n")
        foreach (_n IN LISTS _names_${_h})
            file(APPEND "${out}" "${_n}\n")
        endforeach ()
        file(APPEND "${out}" "${_rule}\n\n${_text_${_h}}\n\n\n")
    endforeach ()

    list(LENGTH _order _n)
    list(LENGTH _closure _nt)
    message(STATUS "kl_write_notices(${W_FOR}): ${_nt} linked targets, ${_n} distinct licences -> ${out}")
endfunction()
