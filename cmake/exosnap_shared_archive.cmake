# The helper hands CMake a private copy. FetchContent and vendor extraction
# can then replace or delete it without holding a lease across build steps.
function(exosnap_shared_archive output sha256)
    if(DEFINED ENV{EXOSNAP_SHARED_CACHE_TOOL})
        set(_tool "$ENV{EXOSNAP_SHARED_CACHE_TOOL}")
        if(NOT IS_ABSOLUTE "${_tool}" OR NOT EXISTS "${_tool}")
            message(FATAL_ERROR "EXOSNAP_SHARED_CACHE_TOOL must point to a compatible exo-dev executable.")
        endif()
    else()
        set(_tool cargo exo-dev)
    endif()

    set(_sources "")
    foreach(_url IN LISTS ARGN)
        list(APPEND _sources --url "${_url}")
    endforeach()
    set(_staging "${output}.exo-incoming")
    file(REMOVE "${_staging}")
    execute_process(
        COMMAND ${_tool} cache-archive --store "$ENV{EXOSNAP_SHARED_CACHE_DIR}"
            --sha256 "${sha256}" --output "${_staging}" ${_sources}
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
        RESULT_VARIABLE _status)
    if(NOT _status STREQUAL "0")
        file(REMOVE "${_staging}")
        message(FATAL_ERROR "Shared archive materialization failed for ${output}: ${_status}")
    endif()
    file(RENAME "${_staging}" "${output}")
endfunction()
