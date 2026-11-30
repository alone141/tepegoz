# The installers, made by cpack from one staged install of this build:
#   tepegoz_VERSION_ARCH.deb         for Ubuntu and Debian: apt install ./FILE, removed with apt remove or purge;
#   tepegoz-VERSION-linux-ARCH.run   for any Linux with systemd: sudo sh FILE, removed with the uninstall.sh it
#                                    leaves in the share directory.
# Both put the configuration in place when the machine has none, keep one that is there, enable the unit and start
# the manager, as cmake --install's own steps do. Made with: cmake --build BUILD --target installers
# Included by packaging/CMakeLists.txt when TEPEGOZ_PACKAGING is on, after every install() of the project.

if(NOT CMAKE_INSTALL_PREFIX STREQUAL "/usr")
    message(WARNING "TEPEGOZ_PACKAGING with CMAKE_INSTALL_PREFIX=${CMAKE_INSTALL_PREFIX}: the installers put the "
                    "programs there. Packages usually install into /usr: -DCMAKE_INSTALL_PREFIX=/usr")
endif()

set(TEPEGOZ_PACKAGE_CONTACT "Tepegoz maintainers" CACHE STRING
    "The .deb's Maintainer field, such as \"Name <address>\"")

set(installers_dir ${CMAKE_CURRENT_SOURCE_DIR}/installers)
set(installers_out ${CMAKE_CURRENT_BINARY_DIR}/installers)

# The paths the install scripts work on, without the trailing slash the cache variables have.
string(REGEX REPLACE "/+$" "" CONFIG_DIR "${TEPEGOZ_CONFIG_DIR}")
string(REGEX REPLACE "/+$" "" SHARE_DIR "${TEPEGOZ_SHARE_DIR}")
string(REGEX REPLACE "/+$" "" LOG_DIR "${TEPEGOZ_LOG_DIR}")
# Where the web page records logs by default: web_child::default_records_folder is in this folder.
set(STATE_DIR "/var/lib/tepegoz")

# The .deb's maintainer scripts. dpkg runs them as root on the machine that installs the package.
foreach(script IN ITEMS preinst postinst prerm postrm)
    configure_file(${installers_dir}/${script}.in ${installers_out}/deb/${script} @ONLY NEWLINE_STYLE UNIX
                   FILE_PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE GROUP_READ GROUP_EXECUTE WORLD_READ
                                    WORLD_EXECUTE)
endforeach()

# The .run's first part, the installing script, and the uninstall.sh it leaves. The version is put in by
# MakeRunInstaller.cmake when cpack runs, as __TEPEGOZ_VERSION__ is replaced.
configure_file(${installers_dir}/tepegoz.run.in ${installers_out}/run/tepegoz.run @ONLY NEWLINE_STYLE UNIX)
configure_file(${installers_dir}/uninstall.sh.in ${installers_out}/run/uninstall.sh @ONLY NEWLINE_STYLE UNIX)

set(CPACK_PACKAGE_NAME "tepegoz")
set(CPACK_PACKAGE_VENDOR "Tepegoz")
set(CPACK_PACKAGE_CONTACT "${TEPEGOZ_PACKAGE_CONTACT}")
set(CPACK_PACKAGE_DESCRIPTION_SUMMARY
    "Starts and supervises services, and shows them in a web page and in the Goz monitor GUI")
set(CPACK_PACKAGE_DESCRIPTION
    "Tepegoz starts the services of /etc/tepegoz/tepegoz.yaml in dependency order, restarts them, watches their \
heartbeats and stops them, each in a cgroup of its own. A web page on port 6672 shows them to any browser on the \
network, and the Goz desktop GUI is installed beside it.")
set(CPACK_PACKAGE_VERSION "${PROJECT_VERSION}")
set(CPACK_PACKAGE_CHECKSUM SHA256)
set(CPACK_STRIP_FILES ON)
# Install into the staging area with DESTDIR, so destinations outside the prefix, such as /etc, land in it too.
set(CPACK_SET_DESTDIR ON)
# Folders as on any system, whatever the umask of the machine that builds: one with umask 0 would otherwise ship
# world-writable folders, which dpkg would create so on the target.
set(CPACK_INSTALL_DEFAULT_DIRECTORY_PERMISSIONS
    OWNER_READ OWNER_WRITE OWNER_EXECUTE GROUP_READ GROUP_EXECUTE WORLD_READ WORLD_EXECUTE)
set(CPACK_GENERATOR "DEB;External")
set(CPACK_OUTPUT_FILE_PREFIX "${CMAKE_BINARY_DIR}/installers")
# Sets the version from git each time cpack runs (PackageVersion.cmake).
set(CPACK_PROJECT_CONFIG_FILE "${installers_dir}/PackageVersion.cmake")
set(CPACK_TEPEGOZ_SOURCE_DIR "${PROJECT_SOURCE_DIR}")
set(CPACK_TEPEGOZ_PROJECT_VERSION "${PROJECT_VERSION}")
find_package(Git QUIET)
set(CPACK_TEPEGOZ_GIT "${GIT_EXECUTABLE}")

# The .deb.
set(CPACK_DEBIAN_FILE_NAME DEB-DEFAULT)
set(CPACK_DEBIAN_PACKAGE_SECTION admin)
set(CPACK_DEBIAN_PACKAGE_PRIORITY optional)
# The C and C++ libraries the program needs, found by dpkg-shlibdeps, come after these.
set(CPACK_DEBIAN_PACKAGE_SHLIBDEPS ON)
set(CPACK_DEBIAN_PACKAGE_DEPENDS "systemd")
# Goz, the desktop GUI, runs on Python 3 with PyQt6 and pyzmq, which pip installs (see the usage guide).
set(CPACK_DEBIAN_PACKAGE_RECOMMENDS "python3")
set(CPACK_DEBIAN_PACKAGE_CONTROL_EXTRA
    ${installers_out}/deb/preinst ${installers_out}/deb/postinst ${installers_out}/deb/prerm
    ${installers_out}/deb/postrm)
set(CPACK_DEBIAN_PACKAGE_CONTROL_STRICT_PERMISSION ON)

# The .run, made by MakeRunInstaller.cmake from the staged install.
set(CPACK_EXTERNAL_ENABLE_STAGING ON)
set(CPACK_EXTERNAL_PACKAGE_SCRIPT "${installers_dir}/MakeRunInstaller.cmake")
set(CPACK_TEPEGOZ_RUN_HEADER "${installers_out}/run/tepegoz.run")
set(CPACK_TEPEGOZ_RUN_UNINSTALL "${installers_out}/run/uninstall.sh")
set(CPACK_TEPEGOZ_SHARE_DIR "${SHARE_DIR}")
set(CPACK_TEPEGOZ_ARCH "${CMAKE_SYSTEM_PROCESSOR}")

include(CPack)

# cmake --build BUILD --target installers: cpack, which builds what is out of date first, and then the .json the
# External generator leaves beside the .run removed (RemoveDescription.cmake). The package target makes the same
# installers and keeps the .json.
add_custom_target(installers
    COMMAND ${CMAKE_CPACK_COMMAND} --config ${CMAKE_BINARY_DIR}/CPackConfig.cmake
    COMMAND ${CMAKE_COMMAND} -DFOLDER=${CPACK_OUTPUT_FILE_PREFIX} -P ${installers_dir}/RemoveDescription.cmake
    WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
    COMMENT "Making the .deb and the .run in ${CPACK_OUTPUT_FILE_PREFIX}"
    VERBATIM)
