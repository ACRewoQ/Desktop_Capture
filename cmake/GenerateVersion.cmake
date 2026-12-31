# Runs at every build (target dc_version_header): writes generated/dc/version.hpp from the commit the
# source tree is at. configure_file only touches the file when the text changes, so an unchanged
# commit rebuilds nothing. Without git (a source zip) the commit reads "unknown".
# Inputs: SRC, OUT, VERSION, MAJOR, MINOR, PATCH.
set(DC_VERSION_NUMBER "${VERSION}")
set(PROJECT_VERSION_MAJOR "${MAJOR}")
set(PROJECT_VERSION_MINOR "${MINOR}")
set(PROJECT_VERSION_PATCH "${PATCH}")
set(DC_COMMIT "unknown")
set(DC_COMMIT_DATE "no date")
find_package(Git QUIET)
if(GIT_FOUND)
    execute_process(COMMAND "${GIT_EXECUTABLE}" -C "${SRC}" log -1 "--format=%h %cd" --date=format:%Y-%m-%d
                    OUTPUT_VARIABLE out RESULT_VARIABLE rc OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
    if(rc EQUAL 0 AND out)
        string(REPLACE " " ";" parts "${out}")
        list(GET parts 0 DC_COMMIT)
        list(GET parts 1 DC_COMMIT_DATE)
        execute_process(COMMAND "${GIT_EXECUTABLE}" -C "${SRC}" status --porcelain --untracked-files=no
                        OUTPUT_VARIABLE dirty RESULT_VARIABLE rc2 OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
        if(rc2 EQUAL 0 AND dirty)
            string(APPEND DC_COMMIT "+")
        endif()
    endif()
endif()
configure_file("${SRC}/cmake/version.hpp.in" "${OUT}" @ONLY)
