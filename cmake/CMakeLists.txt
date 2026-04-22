cmake_minimum_required(VERSION 3.15)
project(Verovio)


set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
include(CTest)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

#if (APPLE)
#    set(CMAKE_MACOSX_RPATH ON)
#endif (APPLE)
set(CMAKE_ANDROID_API 28)

option(VRV_DYNAMIC_CAST         "Enable <dynamic_cast>"                        OFF)
option(NO_DARMS_SUPPORT         "Disable DARMS support"                        ON)
option(NO_PAE_SUPPORT           "Disable Plaine & Easie support"               ON)
option(NO_ABC_SUPPORT           "Disable ABC support"                          ON)
option(NO_MUSICXML_SUPPORT      "Disable MusicXML support"                     OFF)
option(NO_MXL_SUPPORT           "Disable compressed MusicXML support"          OFF)
option(NO_HUMDRUM_SUPPORT       "Disable Humdrum support"                      ON)
option(MUSICXML_DEFAULT_HUMDRUM "Enable MusicXML to Humdrum by default"        OFF)
option(NO_EDIT_SUPPORT          "Disable editor code"                          OFF)
option(NO_RUNTIME               "Disable runtime clock support"                ON)
option(BUILD_AS_LIBRARY         "Build Verovio as library"                     OFF)
option(BUILD_AS_ANDROID_LIBRARY "Build Verovio as library for Android"         ON)
option(USE_PAE_OLD_PARSER       "Use old PAE parser"                           OFF)

if (NO_HUMDRUM_SUPPORT AND MUSICXML_DEFAULT_HUMDRUM)
    message(FATAL_ERROR "Default MusicXML to Humdrum cannot be enabled by default without Humdrum support")
endif()

# Sets the compile-time value for the RESOURCE_DIR macro in the source code.
add_compile_definitions(RESOURCE_DIR="${CMAKE_INSTALL_PREFIX}/share/verovio")

include_directories(
    ../include
    ../include/crc
    ../include/midi
    ../include/hum
    ../include/json
    ../include/pugi
    ../include/zip
    ../include/vrv
    ../libmei/dist
    ../libmei/addons
)

if(WIN32)
    include_directories(../include/win32)
endif()

if(CMAKE_BUILD_TYPE MATCHES Debug)
    message(STATUS "Enabling debug information")
    add_definitions(-g)
    add_definitions(-DDEBUG)
endif()

# jsonxx raises -Wdollar-in-identifier-extension
# gcc 8.3.1 does not like -Wdollar-in-identifier-extension option.
add_definitions(-Wall -W -pedantic -Wno-unused-parameter -Wno-dollar-in-identifier-extension)
add_definitions(-std=c++20)

# extra warnings similar to Xcode compiling settings (most probably covered by -Wall):
# https://github.com/llvm-mirror/clang/blob/master/include/clang/Basic/DiagnosticGroups.td
# non-gcc: add_definitions(-Wblock-capture-autoreleasing)
# non-gcc: add_definitions(-Wbool-conversion)
# non-gcc: add_definitions(-Wconstant-conversion)
add_definitions(-Wdeprecated-declarations)
add_definitions(-Wempty-body)
# non-gcc: add_definitions(-Wenum-conversion)
# non-gcc: add_definitions(-Winfinite-recursion)
# non-gcc (ObjC only): add_definitions(-Wint-conversion)
add_definitions(-Winvalid-offsetof)
# non-gcc: add_definitions(-Wmove)
# non-gcc: add_definitions(-Wno-c++11-extensions)
# non-gcc: add_definitions(-Wno-comma)
add_definitions(-Wno-conversion)
# non-gcc: add_definitions(-Wno-exit-time-destructors)
add_definitions(-Wno-float-conversion)
# non-gcc: add_definitions(-Wno-four-char-constants)
add_definitions(-Wno-missing-braces)
add_definitions(-Wno-missing-field-initializers)
# non-gcc (ObjC only): add_definitions(-Wno-missing-prototypes)
# non-gcc: add_definitions(-Wno-newline-eof)
# non-gcc: add_definitions(-Wno-non-virtual-dtor)
add_definitions(-Wno-overloaded-virtual)
# non-gcc: add_definitions(-Wno-semicolon-before-method-body)
add_definitions(-Wno-shadow)
add_definitions(-Wno-sign-conversion)
add_definitions(-Wno-trigraphs)
add_definitions(-Wno-unknown-pragmas)
add_definitions(-Wno-unused-label)
# non-gcc: add_definitions(-Wnon-literal-null-conversion)
# non-gcc: add_definitions(-Wobjc-literal-conversion)
add_definitions(-Wparentheses)
# non-gcc: add_definitions(-Wrange-loop-analysis)
# non-gcc: add_definitions(-Wshorten-64-to-32)
# non-gcc: (ObjC only: add_definitions(-Wstrict-prototypes)
add_definitions(-Wswitch)
add_definitions(-Wuninitialized)
add_definitions(-Wunreachable-code)
add_definitions(-Wunused-function)
add_definitions(-Wunused-value)
add_definitions(-Wunused-variable)

#execute_process(
#    COMMAND ../tools/get_git_commit.sh
#    WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
#    OUTPUT_VARIABLE GIT_COMMIT
#)

if(VRV_DYNAMIC_CAST)
    add_definitions(-DVRV_DYNAMIC_CAST)
endif()

if(NO_DARMS_SUPPORT)
    add_definitions(-DNO_DARMS_SUPPORT)
endif()

if(NO_PAE_SUPPORT)
    add_definitions(-DNO_PAE_SUPPORT)
elseif(USE_PAE_OLD_PARSER)
    add_definitions(-DUSE_PAE_OLD_PARSER)
endif()

if(NO_ABC_SUPPORT)
    add_definitions(-DNO_ABC_SUPPORT)
endif()

if(NO_MUSICXML_SUPPORT)
    add_definitions(-DNO_MUSICXML_SUPPORT)
endif()

if(NO_MXL_SUPPORT)
    add_definitions(-DNO_MXL_SUPPORT)
endif()

if(NO_HUMDRUM_SUPPORT)
    add_definitions(-DNO_HUMDRUM_SUPPORT)
else()
    file(GLOB hum_SRC "../src/hum/*.cpp")
    if (MUSICXML_DEFAULT_HUMDRUM)
        add_definitions(-DMUSICXML_DEFAULT_HUMDRUM)
    endif()
endif()

if(NO_EDIT_SUPPORT)
    add_definitions(-DNO_EDIT_SUPPORT)
endif()

if(NO_RUNTIME)
    add_definitions(-DNO_RUNTIME)
endif()

file(GLOB verovio_SRC "../src/*.cpp")
file(GLOB libmei_dist_SRC "../libmei/dist/*.cpp")
file(GLOB libmei_addons_SRC "../libmei/addons/*.cpp")
#file(GLOB midi_SRC "../src/midi/*.cpp")
file(GLOB crc_SRC "../src/crc/*.cpp")

# Add header files to custom target, otherwise they are not shown in some IDEs (e.g. QtCreator)
#file(GLOB_RECURSE LibFiles "../include/*.h")
#add_custom_target(headers SOURCES ${LibFiles})

set(all_SRC
    ${verovio_SRC}
    ${libmei_dist_SRC}
    ${libmei_addons_SRC}
    ${hum_SRC}
    ${crc_SRC}
#    ${midi_SRC}
    ../src/json/jsonxx.cc
    ../src/pugi/pugixml.cpp
)

##################
# Shared library #
##################
message(STATUS "***** Building Verovio as shared library *****")
#add_library(verovio STATIC "../tools/c_wrapper.cpp" ${all_SRC})
add_library(verovio STATIC  ${all_SRC})
# list all headers to be copied for all installation
#file(GLOB_RECURSE all_HEADERS "../include/*/*.h*" "../libmei/*/*.h*" "../tools/c_wrapper.h")
#message(STATUS "all_HEADERS ${all_HEADERS}")
#    target_include_directories(verovio public ${all_HEADERS})
target_include_directories(verovio PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/../include>
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/../include/vrv>
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/../include/json>
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/../include/pugi>
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/../libmei/dist>
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/../libmei/addons>
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/../../midifile/include>
)
find_library(log-lib log)
set(VRV_PLATFORM_LIBS "")
if(log-lib)
    list(APPEND VRV_PLATFORM_LIBS ${log-lib})
endif()
# Setting for the linker to align segments at 16 KB (0x4000)
#set(CMAKE_SHARED_LINKER_FLAGS "${CMAKE_SHARED_LINKER_FLAGS} -Wl,-z,max-page-size=0x4000")
target_link_libraries(verovio ${VRV_PLATFORM_LIBS})

if(BUILD_TESTING)
    add_executable(jpwabc_parser_tests
        ../tests/jpwabc_parser_tests.cpp
        ../src/midi/Binasc.cpp
        ../src/midi/MidiEvent.cpp
        ../src/midi/MidiEventList.cpp
        ../src/midi/MidiFile.cpp
        ../src/midi/MidiMessage.cpp
    )
    target_link_libraries(jpwabc_parser_tests verovio ${VRV_PLATFORM_LIBS})
    add_test(NAME jpwabc_parser_tests COMMAND jpwabc_parser_tests)
    set_tests_properties(jpwabc_parser_tests PROPERTIES LABELS "jpwabc_gate")

    add_executable(jpwabc_batch_regression
        ../tests/jpwabc_batch_regression.cpp
        ../src/midi/Binasc.cpp
        ../src/midi/MidiEvent.cpp
        ../src/midi/MidiEventList.cpp
        ../src/midi/MidiFile.cpp
        ../src/midi/MidiMessage.cpp
    )
    target_link_libraries(jpwabc_batch_regression verovio ${VRV_PLATFORM_LIBS})
    add_test(NAME jpwabc_batch_regression
        COMMAND jpwabc_batch_regression ${CMAKE_CURRENT_SOURCE_DIR}/../jpabc-data)
    set_tests_properties(jpwabc_batch_regression PROPERTIES LABELS "jpwabc_gate")

    add_executable(jpwabc_mei_snapshot
        ../tests/jpwabc_mei_snapshot.cpp
        ../src/midi/Binasc.cpp
        ../src/midi/MidiEvent.cpp
        ../src/midi/MidiEventList.cpp
        ../src/midi/MidiFile.cpp
        ../src/midi/MidiMessage.cpp
    )
    target_link_libraries(jpwabc_mei_snapshot verovio ${VRV_PLATFORM_LIBS})
    add_test(NAME jpwabc_mei_snapshot
        COMMAND jpwabc_mei_snapshot ${CMAKE_CURRENT_SOURCE_DIR}/../jpabc-data ${CMAKE_CURRENT_SOURCE_DIR}/../tests/golden/jpwabc)
    set_tests_properties(jpwabc_mei_snapshot PROPERTIES LABELS "jpwabc_gate")
    add_test(NAME jpwabc_mei_snapshot_qml_fixtures
        COMMAND jpwabc_mei_snapshot --fixtures ${CMAKE_CURRENT_SOURCE_DIR}/../tests/fixtures ${CMAKE_CURRENT_SOURCE_DIR}/../tests/golden/jpwabc_qml)
    set_tests_properties(jpwabc_mei_snapshot_qml_fixtures PROPERTIES LABELS "jpwabc_gate")
    add_test(NAME jpwabc_mei_snapshot_repeat_boundaries_min
        COMMAND jpwabc_mei_snapshot --fixtures ${CMAKE_CURRENT_SOURCE_DIR}/../tests/fixtures/jpwabc_repeat_boundaries_min ${CMAKE_CURRENT_SOURCE_DIR}/../tests/golden/jpwabc_qml/jpwabc_repeat_boundaries_min)
    set_tests_properties(jpwabc_mei_snapshot_repeat_boundaries_min PROPERTIES LABELS "jpwabc_gate")
    add_test(NAME jpwabc_mei_snapshot_duration_dot_min
        COMMAND jpwabc_mei_snapshot --fixtures ${CMAKE_CURRENT_SOURCE_DIR}/../tests/fixtures/jpwabc_duration_dot_min ${CMAKE_CURRENT_SOURCE_DIR}/../tests/golden/jpwabc_qml/jpwabc_duration_dot_min)
    set_tests_properties(jpwabc_mei_snapshot_duration_dot_min PROPERTIES LABELS "jpwabc_gate")
    add_test(NAME jpwabc_mei_snapshot_jpword_output
        COMMAND jpwabc_mei_snapshot --full-mei --fixtures ${CMAKE_CURRENT_SOURCE_DIR}/../jpword_output ${CMAKE_CURRENT_SOURCE_DIR}/../jpword_output)
    set_tests_properties(jpwabc_mei_snapshot_jpword_output PROPERTIES LABELS "jpwabc_gate")

    add_executable(jpwabc_qml_semantic_check
        ../tests/jpwabc_qml_semantic_check.cpp
        ../src/midi/Binasc.cpp
        ../src/midi/MidiEvent.cpp
        ../src/midi/MidiEventList.cpp
        ../src/midi/MidiFile.cpp
        ../src/midi/MidiMessage.cpp
    )
    target_link_libraries(jpwabc_qml_semantic_check verovio ${VRV_PLATFORM_LIBS})
    add_test(NAME jpwabc_qml_semantic_check
        COMMAND jpwabc_qml_semantic_check ${CMAKE_CURRENT_SOURCE_DIR}/../tests/fixtures ${CMAKE_CURRENT_SOURCE_DIR}/../tests/mei_assertions.yaml ${CMAKE_BINARY_DIR}/reports/m007_tie_report.tsv ${CMAKE_BINARY_DIR}/reports/m007_tie_summary.txt)
    set_tests_properties(jpwabc_qml_semantic_check PROPERTIES LABELS "jpwabc_gate")

    add_custom_target(jpwabc_gate
        COMMAND ${CMAKE_CTEST_COMMAND} --output-on-failure -L jpwabc_gate
        DEPENDS jpwabc_parser_tests jpwabc_batch_regression jpwabc_mei_snapshot jpwabc_qml_semantic_check
        WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
        COMMENT "Run JPWABC default gate tests")
endif()

#install(TARGETS verovio
#        # for executables and dll on Win
#        RUNTIME DESTINATION bin
#        # shared libraries
#        LIBRARY DESTINATION lib
#        # for static libraries
#        ARCHIVE DESTINATION lib
#        # public headers
#        INCLUDES DESTINATION include
#)
#install(
#    DIRECTORY ../data/
#    DESTINATION share/verovio
#    FILES_MATCHING PATTERN "*.xml" PATTERN "*.svg" PATTERN "*.css"
#)
## install all headers in /usr/local/include/verovio
#if (BUILD_AS_LIBRARY)
#    install(FILES ${all_HEADERS} DESTINATION include/verovio)
#endif()
