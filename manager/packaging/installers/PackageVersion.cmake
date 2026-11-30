# Run by cpack for each installer (CPACK_PROJECT_CONFIG_FILE): sets the version from git when cpack runs, so a new
# commit needs no new configure. At a release tag it is the project's version, 0.2.0 at v0.2.0. After the tag it
# adds the count of commits since and the last commit, 0.2.0+git30.27d0ae5, so a build of unreleased work is not
# taken for the release, and a later build sorts after an earlier one. Without git, or without the tag, it is the
# project's version. Changes not yet committed are not marked: they are not seen reliably through a checkout that
# Windows shares.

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
endif()

set(CPACK_PACKAGE_VERSION "${version}")
set(CPACK_DEBIAN_PACKAGE_VERSION "${version}")
set(CPACK_PACKAGE_FILE_NAME "tepegoz-${version}-linux-${CPACK_TEPEGOZ_ARCH}")
