# Run by cpack for each installer (CPACK_PROJECT_CONFIG_FILE): sets the version from git when cpack runs, so a new
# commit needs no new configure.
# - At a release tag it is the project's version: 0.2.0 at v0.2.0.
# - After the tag it adds the count of commits since and the last commit, 0.2.0+git30.27d0ae5, so a build of
#   unreleased work is not taken for the release, and a later build sorts after an earlier one.
# - With changes not yet committed it also adds "dirty" and the time of the build in UTC, as in
#   0.2.0+git30.27d0ae5.dirty.202611301735: two such builds of one commit are told apart, and both sort after the
#   commit's own build and before the next commit's. The changes are found blind to line endings, which a checkout
#   that Windows shares has as CRLF while git keeps LF: git diff --quiet answers 1 only for a change beyond them,
#   where --name-only would still list every file whose line endings differ.
# Without git, or without the tag, it is the project's version, with "dirty" only when git can tell.

set(version "${CPACK_TEPEGOZ_PROJECT_VERSION}")
if(CPACK_TEPEGOZ_GIT)
    execute_process(
        COMMAND "${CPACK_TEPEGOZ_GIT}" describe --tags --long --match "v${CPACK_TEPEGOZ_PROJECT_VERSION}"
        WORKING_DIRECTORY "${CPACK_TEPEGOZ_SOURCE_DIR}"
        OUTPUT_VARIABLE described
        OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET
        RESULT_VARIABLE describe_failed)
    if(NOT describe_failed AND described MATCHES "-([0-9]+)-g([0-9a-f]+)$" AND NOT CMAKE_MATCH_1 STREQUAL "0")
        set(version "${CPACK_TEPEGOZ_PROJECT_VERSION}+git${CMAKE_MATCH_1}.${CMAKE_MATCH_2}")
    endif()

    execute_process(
        COMMAND "${CPACK_TEPEGOZ_GIT}" diff --quiet --ignore-cr-at-eol HEAD --
        WORKING_DIRECTORY "${CPACK_TEPEGOZ_SOURCE_DIR}"
        OUTPUT_QUIET
        ERROR_QUIET
        RESULT_VARIABLE diff_result)
    # 0: nothing changed; 1: changed; anything else: git could not tell.
    if(diff_result EQUAL 1)
        string(TIMESTAMP built "%Y%m%d%H%M" UTC)
        if(version MATCHES "\\+")
            set(version "${version}.dirty.${built}")
        else()
            set(version "${version}+dirty.${built}")
        endif()
    endif()
endif()

set(CPACK_PACKAGE_VERSION "${version}")
set(CPACK_DEBIAN_PACKAGE_VERSION "${version}")
set(CPACK_PACKAGE_FILE_NAME "tepegoz-${version}-linux-${CPACK_TEPEGOZ_ARCH}")
