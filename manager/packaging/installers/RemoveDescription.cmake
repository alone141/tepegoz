# Run by the installers target after cpack, with -DFOLDER=<the installers' folder>: cpack's External generator,
# which makes the .run, also leaves a .json that describes the staged install for an outside packaging tool.
# MakeRunInstaller.cmake has no use for it once the .run is made, so it and its checksum are removed, leaving
# only the installers and their checksums.

file(GLOB descriptions "${FOLDER}/*.json" "${FOLDER}/*.json.sha256")
if(descriptions)
    file(REMOVE ${descriptions})
endif()
