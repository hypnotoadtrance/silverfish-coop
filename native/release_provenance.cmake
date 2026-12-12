function(silverfish_release_provenance target component)
    set(SILVERFISH_RELEASE_REVISION "" CACHE STRING "Full clean Git commit to stamp into the release DLL")
    if(NOT SILVERFISH_RELEASE_REVISION)
        return()
    endif()
    string(LENGTH "${SILVERFISH_RELEASE_REVISION}" revision_length)
    if((NOT revision_length EQUAL 40 AND NOT revision_length EQUAL 64) OR
       NOT SILVERFISH_RELEASE_REVISION MATCHES "^[0-9a-f]+$")
        message(FATAL_ERROR "Supply the full lowercase Git commit for the release DLL.")
    endif()

    find_package(Git REQUIRED)
    get_filename_component(source_root "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/.." ABSOLUTE)
    set(stamp "${CMAKE_CURRENT_BINARY_DIR}/$<CONFIG>/${target}_provenance.cpp")
    file(GENERATE OUTPUT "${stamp}" CONTENT
        "extern \"C\" __declspec(dllexport) const char* SilverfishReleaseProvenanceV1()\n{\n    return \"SilverfishReleaseProvenanceV1|${component}|$<CONFIG>|${SILVERFISH_RELEASE_REVISION}\";\n}\n")
    add_custom_target(${target}ReleaseSourceCheck
        COMMAND "${CMAKE_COMMAND}" "-DGIT=${GIT_EXECUTABLE}" "-DSOURCE_ROOT=${source_root}"
            "-DREVISION=${SILVERFISH_RELEASE_REVISION}"
            -P "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/verify_release_source.cmake"
        VERBATIM)
    add_dependencies(${target} ${target}ReleaseSourceCheck)
    target_sources(${target} PRIVATE "${stamp}")
endfunction()
