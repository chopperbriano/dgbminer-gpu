# Writes OUT (build_id.h) with DGB_BUILD_ID = the git commit, plus "+" when
# the tree has uncommitted changes, so a log or a bench report names the
# exact source it came from. Rewritten only when it changes, so it does not
# force a rebuild by itself. Run on every build (see CMakeLists.txt).
set(_id "unknown")
find_package(Git QUIET)
if(GIT_FOUND)
    execute_process(COMMAND "${GIT_EXECUTABLE}" rev-parse --short=7 HEAD
        WORKING_DIRECTORY "${SRC}" OUTPUT_VARIABLE _hash
        OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET RESULT_VARIABLE _rc)
    if(_rc EQUAL 0 AND _hash)
        set(_id "${_hash}")
        execute_process(COMMAND "${GIT_EXECUTABLE}" status --porcelain --untracked-files=no
            WORKING_DIRECTORY "${SRC}" OUTPUT_VARIABLE _dirty
            OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
        if(_dirty)
            set(_id "${_id}+")
        endif()
    endif()
endif()
set(_text "#define DGB_BUILD_ID \"${_id}\"\n")
if(EXISTS "${OUT}")
    file(READ "${OUT}" _old)
endif()
if(NOT "${_old}" STREQUAL "${_text}")
    file(WRITE "${OUT}" "${_text}")
endif()
