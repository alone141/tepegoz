# Run by cpack's External generator (CPACK_EXTERNAL_PACKAGE_SCRIPT) after it staged the install: makes the
# self-extracting tepegoz-VERSION-linux-ARCH.run. That is the installing script tepegoz.run, with its version put
# in, followed by a gzip-compressed tar of the staged files and of the uninstall.sh it leaves behind.

set(work "${CPACK_TOPLEVEL_DIRECTORY}/run")
set(payload "${work}/payload")
file(REMOVE_RECURSE "${work}")
file(MAKE_DIRECTORY "${payload}")

# The staged install, with its empty folders, and uninstall.sh in the share directory.
file(COPY "${CPACK_TEMPORARY_DIRECTORY}/" DESTINATION "${payload}")
# The archive's top entry, ".", as any other folder: the copy gave it the staging folder's mode, which follows the
# umask cpack runs with.
file(CHMOD "${payload}" PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE GROUP_READ GROUP_EXECUTE WORLD_READ
                                    WORLD_EXECUTE)
file(MAKE_DIRECTORY "${payload}${CPACK_TEPEGOZ_SHARE_DIR}")
file(COPY "${CPACK_TEPEGOZ_RUN_UNINSTALL}" DESTINATION "${payload}${CPACK_TEPEGOZ_SHARE_DIR}"
     FILE_PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE GROUP_READ GROUP_EXECUTE WORLD_READ WORLD_EXECUTE)

# Owners are not kept: the installer extracts with tar -o, as root, so every file becomes root's. Modes are, and
# the staging's folders have CPACK_INSTALL_DEFAULT_DIRECTORY_PERMISSIONS; the installer makes its own with umask 022.
execute_process(
    COMMAND "${CMAKE_COMMAND}" -E tar cfz "${work}/payload.tar.gz" --format=gnutar .
    WORKING_DIRECTORY "${payload}"
    RESULT_VARIABLE tar_failed)
if(tar_failed)
    message(FATAL_ERROR "The .run's files could not be packed: ${tar_failed}")
endif()

file(READ "${CPACK_TEPEGOZ_RUN_HEADER}" header)
string(REPLACE "__TEPEGOZ_VERSION__" "${CPACK_PACKAGE_VERSION}" header "${header}")
string(REPLACE "__TEPEGOZ_FILE__" "${CPACK_PACKAGE_FILE_NAME}.run" header "${header}")
file(WRITE "${work}/header.sh" "${header}")

# The header and the archive, byte for byte, one after the other.
set(installer "${work}/${CPACK_PACKAGE_FILE_NAME}.run")
execute_process(
    COMMAND "${CMAKE_COMMAND}" -E cat "${work}/header.sh" "${work}/payload.tar.gz"
    OUTPUT_FILE "${installer}"
    RESULT_VARIABLE cat_failed)
if(cat_failed)
    message(FATAL_ERROR "The .run could not be written: ${cat_failed}")
endif()
file(CHMOD "${installer}"
     PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE GROUP_READ GROUP_EXECUTE WORLD_READ WORLD_EXECUTE)

# cpack copies it next to the .deb and writes its checksum.
set(CPACK_EXTERNAL_BUILT_PACKAGES "${installer}")
