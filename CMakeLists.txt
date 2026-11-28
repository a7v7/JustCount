cmake_minimum_required(VERSION 3.16)
project(JustCount C RC)

# justcount: console program. justcountw: no console, shows the results in a
# window and copies the tempo, for Explorer's "Open with" and drag-and-drop.
add_executable(justcount justcount.c res/justcount.rc)
add_executable(justcountw WIN32 justcount.c res/justcount.rc)
target_compile_definitions(justcountw PRIVATE JUSTCOUNT_GUI)

foreach(target justcount justcountw)
    target_compile_definitions(${target} PRIVATE UNICODE _UNICODE)
    target_compile_options(${target} PRIVATE $<$<COMPILE_LANGUAGE:C>:-Wall -Wextra -municode>)
    target_link_options(${target} PRIVATE -municode -static)
    target_link_libraries(${target} PRIVATE shlwapi comctl32 m)
endforeach()
