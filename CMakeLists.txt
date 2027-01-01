cmake_minimum_required(VERSION 3.20)
project(codelint-core VERSION 1.0.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

# Coverage support option
option(ENABLE_COVERAGE "Enable code coverage instrumentation" OFF)

# Singleton check option (disabled for CI/release builds)
option(ENABLE_SINGLETON_CHECK "Enable Meyer's Singleton pattern detection check" ON)

if(ENABLE_COVERAGE)
    message(STATUS "Enabling code coverage instrumentation")
    # Clang coverage flags
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -fprofile-instr-generate -fcoverage-mapping")
    set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -fprofile-instr-generate -fcoverage-mapping")
    # Linker flags for coverage
    set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} -fprofile-instr-generate")
    set(CMAKE_SHARED_LINKER_FLAGS "${CMAKE_SHARED_LINKER_FLAGS} -fprofile-instr-generate")
endif()

# Find LLVM/Clang
find_package(LLVM REQUIRED CONFIG)
message(STATUS "Found LLVM ${LLVM_PACKAGE_VERSION}")
message(STATUS "Using LLVMConfig.cmake in: ${LLVM_DIR}")

# Set Clang_DIR based on LLVM_DIR
if(NOT DEFINED Clang_DIR)
  get_filename_component(LLVM_DIR_PARENT "${LLVM_DIR}" DIRECTORY)
  set(Clang_DIR "${LLVM_DIR_PARENT}/clang")
endif()
find_package(Clang REQUIRED CONFIG)
message(STATUS "Using ClangConfig.cmake in: ${Clang_DIR}")

# LLVM version detection for compatibility
message(STATUS "LLVM version major: ${LLVM_VERSION_MAJOR}")
if(LLVM_VERSION_MAJOR VERSION_LESS 15)
  message(FATAL_ERROR "codelint requires LLVM 15 or higher, found ${LLVM_VERSION_MAJOR}")
endif()

include_directories(${LLVM_INCLUDE_DIRS})
include_directories(${Clang_INCLUDE_DIRS})
add_definitions(${LLVM_DEFINITIONS})

# Use LLVM's cmake modules
list(APPEND CMAKE_MODULE_PATH "${LLVM_CMAKE_DIR}")
include(AddLLVM)

# Plugin shared library
add_llvm_library(codelint-core SHARED
    src/codelint_plugin/CodelintModule.cpp
    src/codelint_plugin/utils/InitUtils.cpp
    src/codelint_plugin/checks/InitCheck.cpp
    src/codelint_plugin/checks/LintCodeCheck.cpp
    src/codelint_plugin/checks/LocalVarNamingCheck.cpp
    src/codelint_plugin/checks/FunctionSizeCheck.cpp
    src/codelint_plugin/checks/GlobalConstStringCheck.cpp
    src/codelint_plugin/checks/SingletonCheck.cpp
    src/codelint_plugin/checks/StrictBoolConditionCheck.cpp
    src/codelint_plugin/checks/SignedToUnsignedReturnCheck.cpp

    LINK_COMPONENTS
    support
)

target_include_directories(codelint-core PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)

# Pass LLVM version for macro-based compatibility
target_compile_definitions(codelint-core PRIVATE
    CODELINT_LLVM_VERSION_MAJOR=${LLVM_VERSION_MAJOR}
)

if(NOT ENABLE_SINGLETON_CHECK)
    message(STATUS "Disabling singleton pattern detection check")
    target_compile_definitions(codelint-core PRIVATE
        CODELINT_DISABLE_SINGLETON_CHECK
    )
endif()

# Link against clang libraries
target_link_libraries(codelint-core PRIVATE
    clangTidy
    clangTidyPlugin
    clangAST
    clangASTMatchers
    clangBasic
    clangLex
    clangFrontend
    clangTooling
    clangSerialization
    clangSema
    clangAnalysis
    clangDriver
    clangEdit
    clangParse
)

# Set plugin properties
set_target_properties(codelint-core PROPERTIES
    PREFIX ""
    OUTPUT_NAME "codelint-core"
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib"
)

install(TARGETS codelint-core LIBRARY DESTINATION lib/clang-tidy)

add_custom_target(test-lit
    COMMAND bash ${CMAKE_SOURCE_DIR}/tests/run_lit_tests.sh
    WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    DEPENDS codelint-core
    COMMENT "Running lit-style tests"
    VERBATIM
)

option(CODELINT_BUILD_REVIEW_CONTEXT "Build the cpp-review-context CLI" ON)
if(CODELINT_BUILD_REVIEW_CONTEXT)
    # LibTooling does not run the compiler driver, so builtin headers are missing
    # unless the resource directory matches the linked Clang.
    set(CODELINT_CLANG_HINTS "")
    if(DEFINED LLVM_TOOLS_BINARY_DIR)
        list(APPEND CODELINT_CLANG_HINTS "${LLVM_TOOLS_BINARY_DIR}")
    endif()
    if(DEFINED CLANG_INSTALL_PREFIX)
        list(APPEND CODELINT_CLANG_HINTS "${CLANG_INSTALL_PREFIX}/bin")
    endif()
    find_program(CODELINT_CLANG_EXECUTABLE
        NAMES clang clang-${LLVM_VERSION_MAJOR}
        HINTS ${CODELINT_CLANG_HINTS}
    )
    set(CODELINT_CLANG_RESOURCE_DIR "")
    if(CODELINT_CLANG_EXECUTABLE)
        execute_process(
            COMMAND "${CODELINT_CLANG_EXECUTABLE}" -print-resource-dir
            OUTPUT_VARIABLE CODELINT_CLANG_RESOURCE_DIR
            OUTPUT_STRIP_TRAILING_WHITESPACE
            ERROR_QUIET
        )
    endif()
    if(CODELINT_CLANG_RESOURCE_DIR STREQUAL "" OR NOT EXISTS "${CODELINT_CLANG_RESOURCE_DIR}")
        message(FATAL_ERROR "cpp-review-context needs the Clang resource directory for LLVM ${LLVM_PACKAGE_VERSION}")
    endif()
    message(STATUS "cpp-review-context resource dir: ${CODELINT_CLANG_RESOURCE_DIR}")

    find_package(SQLite3)
    if(NOT SQLite3_FOUND)
        find_path(SQLite3_INCLUDE_DIR sqlite3.h)
        find_library(SQLite3_LIBRARY sqlite3)
        if(NOT SQLite3_INCLUDE_DIR OR NOT SQLite3_LIBRARY)
            message(FATAL_ERROR "cpp-review-context needs SQLite3")
        endif()
    endif()

    # libfswatch is dual-licensed GPL-3.0 / Apache-2.0; this project uses Apache-2.0.
    include(FetchContent)
    set(BUILD_LIBS_ONLY ON CACHE BOOL "Build libfswatch only" FORCE)
    set(BUILD_SHARED_LIBS OFF CACHE BOOL "Build shared libraries" FORCE)
    set(USE_NLS OFF CACHE BOOL "Use NLS" FORCE)
    set(BUILD_TESTING OFF CACHE BOOL "Build the testing tree" FORCE)
    FetchContent_Declare(
        fswatch
        GIT_REPOSITORY https://github.com/emcrisostomo/fswatch.git
        GIT_TAG 1.22.0
        GIT_SHALLOW TRUE
    )
    FetchContent_MakeAvailable(fswatch)

    add_executable(cpp-review-context
        src/review/main.cpp
        src/review/Scanner.cpp
        src/review/Snapshot.cpp
        src/review/Store.cpp
        src/review/Urn.cpp
        src/review/Query.cpp
        src/review/QueryEngine.cpp
        src/review/PathPolicy.cpp
        src/review/FileWatch.cpp
        src/review/ReviewServer.cpp
        src/review/ReviewClient.cpp
    )
    target_include_directories(cpp-review-context PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/review
    )
    if(SQLite3_FOUND)
        target_include_directories(cpp-review-context PRIVATE ${SQLite3_INCLUDE_DIRS})
    else()
        target_include_directories(cpp-review-context PRIVATE ${SQLite3_INCLUDE_DIR})
    endif()
    target_compile_definitions(cpp-review-context PRIVATE
        CODELINT_LLVM_VERSION_MAJOR=${LLVM_VERSION_MAJOR}
        "CODELINT_CLANG_RESOURCE_DIR=\"${CODELINT_CLANG_RESOURCE_DIR}\""
    )
    target_link_libraries(cpp-review-context PRIVATE
        clangTooling
        clangIndex
        clangFrontend
        clangAST
        clangBasic
        clangLex
        clangSerialization
    )
    if(TARGET SQLite3::SQLite3)
        target_link_libraries(cpp-review-context PRIVATE SQLite3::SQLite3)
    elseif(TARGET SQLite::SQLite3)
        target_link_libraries(cpp-review-context PRIVATE SQLite::SQLite3)
    else()
        target_link_libraries(cpp-review-context PRIVATE ${SQLite3_LIBRARY})
    endif()
    find_package(Threads REQUIRED)
    target_link_libraries(cpp-review-context PRIVATE Threads::Threads libfswatch)
    set_target_properties(cpp-review-context PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
    )

    add_custom_target(test-review-context
        COMMAND bash ${CMAKE_SOURCE_DIR}/tests/review/run_review_tests.sh
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
        DEPENDS cpp-review-context
        COMMENT "Running cpp-review-context tests"
        VERBATIM
    )
endif()
