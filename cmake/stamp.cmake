# Run at every build: writes version.rc (a VERSIONINFO resource) and sidecar_ver, both carrying
# "<project version>+<git describe>", so each build of the dll names itself and the client can
# tell an extracted copy from the embedded one without reading it. version.rc is rewritten only
# when the string changes, so an unchanged tree does not relink.
execute_process(
        COMMAND git -C "${SOURCE_DIR}" describe --always --dirty
        OUTPUT_VARIABLE GIT
        OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET
        RESULT_VARIABLE GIT_RESULT
)
if(NOT GIT_RESULT EQUAL 0 OR GIT STREQUAL "")
    set(GIT "nogit")
endif()
set(FULL "${VERSION}+${GIT}")

string(REPLACE "." ";" PARTS "${VERSION}")
list(LENGTH PARTS COUNT)
while(COUNT LESS 4)
    list(APPEND PARTS 0)
    list(LENGTH PARTS COUNT)
endwhile()
list(JOIN PARTS "," COMMAS)

set(RC "#include <windows.h>
VS_VERSION_INFO VERSIONINFO
FILEVERSION ${COMMAS}
PRODUCTVERSION ${COMMAS}
FILEFLAGSMASK VS_FFI_FILEFLAGSMASK
FILEFLAGS 0
FILEOS VOS_NT_WINDOWS32
FILETYPE VFT_DLL
FILESUBTYPE VFT2_UNKNOWN
BEGIN
    BLOCK \"StringFileInfo\"
    BEGIN
        BLOCK \"040904b0\"
        BEGIN
            VALUE \"FileDescription\", \"Ori DE randomizer netcode sidecar\"
            VALUE \"FileVersion\", \"${VERSION}\"
            VALUE \"InternalName\", \"NativeWebSocket\"
            VALUE \"OriginalFilename\", \"NativeWebSocket.dll\"
            VALUE \"ProductName\", \"NativeWebSocket\"
            VALUE \"ProductVersion\", \"${FULL}\"
        END
    END
    BLOCK \"VarFileInfo\"
    BEGIN
        VALUE \"Translation\", 0x409, 1200
    END
END
")

set(RC_FILE "${OUT_DIR}/version.rc")
set(OLD "")
if(EXISTS "${RC_FILE}")
    file(READ "${RC_FILE}" OLD)
endif()
if(NOT OLD STREQUAL RC)
    file(WRITE "${RC_FILE}" "${RC}")
endif()
file(WRITE "${OUT_DIR}/sidecar_ver" "${FULL}\n")
message(STATUS "sidecar ${FULL}")
