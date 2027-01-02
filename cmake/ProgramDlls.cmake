# Every program the build makes finds its DLLs beside it (Windows).
#
# Windows loads a program's DLLs from the program's own directory (then the
# system directories and PATH); there is no rpath. A program whose DLL is
# elsewhere cannot start: without a desktop it exits 0xc0000135 at once,
# and with one (GitHub's windows runners, a signed-in console) the loader's
# "DLL not found" box holds it until ctest's timeout, so the failure shows
# as a hang of every test that program runs. The root writes every program
# and DLL to one directory (CMAKE_RUNTIME_OUTPUT_DIRECTORY, CMakeLists.txt);
# this check keeps it so for every program of every package, a package
# that later sets its own runtime directory or links a DLL from elsewhere
# included.
#
# Included by the root: stx_check_program_dlls() registers
# stx_program_dlls, which reads a list generated for every executable
# target of the build ($<TARGET_RUNTIME_DLLS>), and makes it a fixture every
# test requires, so a program without its DLLs fails that one test in a
# second and the tests it would hang are not run. Its negative control,
# stx_program_dlls_control, gives the same check a program without its DLL
# and passes only when the check names it.
#
# Run as a script: cmake -DLIST=<generated list> -P ProgramDlls.cmake.

if(CMAKE_SCRIPT_MODE_FILE)
    set(_stx_missing "")
    function(stx_program program dlls)
        if(NOT EXISTS "${program}")
            return()
        endif()
        get_filename_component(directory "${program}" DIRECTORY)
        set(missing "${_stx_missing}")
        foreach(dll IN LISTS dlls)
            get_filename_component(name "${dll}" NAME)
            if(NOT EXISTS "${directory}/${name}")
                string(APPEND missing "\n  ${program} needs ${name}, which is at ${dll}")
            endif()
        endforeach()
        set(_stx_missing "${missing}" PARENT_SCOPE)
    endfunction()
    if(NOT LIST OR NOT EXISTS "${LIST}")
        message(FATAL_ERROR "ProgramDlls.cmake: -DLIST=<file> names no generated list (${LIST})")
    endif()
    include("${LIST}")
    if(_stx_missing)
        message(FATAL_ERROR "programs whose DLLs are not beside them (Windows would not start them):${_stx_missing}")
    endif()
    return()
endif()

function(_stx_directory_executables directory out)
    get_property(targets DIRECTORY "${directory}" PROPERTY BUILDSYSTEM_TARGETS)
    set(found "")
    foreach(target IN LISTS targets)
        get_target_property(type ${target} TYPE)
        if(type STREQUAL "EXECUTABLE")
            list(APPEND found ${target})
        endif()
    endforeach()
    get_property(children DIRECTORY "${directory}" PROPERTY SUBDIRECTORIES)
    foreach(child IN LISTS children)
        _stx_directory_executables("${child}" child_found)
        list(APPEND found ${child_found})
    endforeach()
    set(${out} ${found} PARENT_SCOPE)
endfunction()

function(_stx_directory_tests directory)
    get_property(tests DIRECTORY "${directory}" PROPERTY TESTS)
    if(tests)
        set_property(TEST ${tests} DIRECTORY "${directory}" APPEND PROPERTY FIXTURES_REQUIRED stx_program_dlls)
    endif()
    get_property(children DIRECTORY "${directory}" PROPERTY SUBDIRECTORIES)
    foreach(child IN LISTS children)
        _stx_directory_tests("${child}")
    endforeach()
endfunction()

# Call once at the end of the root CMakeLists.txt, after every package.
function(stx_check_program_dlls)
    _stx_directory_executables("${CMAKE_SOURCE_DIR}" programs)
    set(content "")
    foreach(program IN LISTS programs)
        string(APPEND content "stx_program(\"$<TARGET_FILE:${program}>\" \"$<TARGET_RUNTIME_DLLS:${program}>\")\n")
    endforeach()
    set(list "${CMAKE_BINARY_DIR}/stx_program_dlls-$<CONFIG>.cmake")
    file(GENERATE OUTPUT "${list}" CONTENT "${content}")
    # The control: cmake itself, which has no stx_program_dlls_control.dll
    # beside it.
    set(control "${CMAKE_BINARY_DIR}/stx_program_dlls_control.cmake")
    file(WRITE "${control}" "stx_program(\"${CMAKE_COMMAND}\" \"${CMAKE_BINARY_DIR}/stx_program_dlls_control.dll\")\n")

    # Every test requires the check, so its failure leaves them not run
    # (set_property(TEST ... DIRECTORY) is CMake 3.28's; the check still
    # runs first without it).
    if(CMAKE_VERSION VERSION_GREATER_EQUAL 3.28)
        _stx_directory_tests("${CMAKE_SOURCE_DIR}")
    endif()
    add_test(NAME stx_program_dlls
        COMMAND "${CMAKE_COMMAND}" "-DLIST=${list}" -P "${CMAKE_CURRENT_FUNCTION_LIST_FILE}")
    set_tests_properties(stx_program_dlls PROPERTIES FIXTURES_SETUP stx_program_dlls)
    add_test(NAME stx_program_dlls_control
        COMMAND "${CMAKE_COMMAND}" "-DLIST=${control}" -P "${CMAKE_CURRENT_FUNCTION_LIST_FILE}")
    set_tests_properties(stx_program_dlls_control PROPERTIES
        PASS_REGULAR_EXPRESSION "needs stx_program_dlls_control.dll, which is at")
endfunction()
