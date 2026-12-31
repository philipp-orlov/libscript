cmake_minimum_required(VERSION 3.16)
project(libscript VERSION 0.1.0 LANGUAGES CXX)

# ---- what to build -----------------------------------------------------------
option(SCRIPT_BUILD_TESTS "Build the test suites" ON)
option(SCRIPT_BUILD_EXAMPLES "Build the examples" ON)
option(SCRIPT_BUILD_TOOLS "Build the script command line tool" ON)
option(SCRIPT_BUILD_BENCHMARKS "Build bench/, what a long run costs" OFF)
option(SCRIPT_BUILD_SHARED "Build a shared library instead of a static one" OFF)
option(SCRIPT_ENABLE_ASAN "Build with address+undefined sanitizers" OFF)
option(SCRIPT_WARNINGS_AS_ERRORS "Turn compiler warnings into errors" OFF)

# ---- which languages ---------------------------------------------------------
# Every language is on by default. Turning one off drops its front end, its
# tests and its examples; an engine is dropped once no language needs it.
option(SCRIPT_LANG_CSHARP "C#: statically typed, on the typed engine" ON)
option(SCRIPT_LANG_TYPESCRIPT "TypeScript: checked, erased, on the vm core" ON)
option(SCRIPT_LANG_JAVASCRIPT "JavaScript: on the vm core" ON)
option(SCRIPT_LANG_PYTHON "Python: on the vm core" ON)
option(SCRIPT_LANG_C "C: statically typed, on the typed engine" ON)
option(SCRIPT_LANG_CPP "C++: the C front end's dialect with classes and the standard containers, on the typed engine" ON)
option(SCRIPT_LANG_LUA "Lua: on the vm core" ON)
option(SCRIPT_ENABLE_JIT "Compile the arm64 and x86-64 code generators for the typed engine" ON)

# ---- the vm core ------------------------------------------------------------
# The core that runs JavaScript, TypeScript, Python and Lua (docs/vm-core.md).
# Before, the option did nothing and its default was 0: a build directory from then has 0 in its cache, with the old text.
get_property(script_tiers_doc CACHE SCRIPT_VM_TIERS PROPERTY HELPSTRING)
if(script_tiers_doc MATCHES "compiled in")
    unset(SCRIPT_VM_TIERS CACHE)
endif()
set(SCRIPT_VM_TIERS "2" CACHE STRING "Highest tier the vm core runs: 0 interpreter, 1 baseline, 2 optimizing")
set_property(CACHE SCRIPT_VM_TIERS PROPERTY STRINGS 0 1 2)
if(NOT SCRIPT_VM_TIERS MATCHES "^[012]$")
    message(FATAL_ERROR "SCRIPT_VM_TIERS must be 0, 1 or 2, not '${SCRIPT_VM_TIERS}'")
endif()
set(SCRIPT_VM_DISPATCH "goto" CACHE STRING "Interpreter dispatch: goto, or tail (guaranteed tail calls)")
set_property(CACHE SCRIPT_VM_DISPATCH PROPERTY STRINGS goto tail)
if(NOT SCRIPT_VM_DISPATCH MATCHES "^(goto|tail)$")
    message(FATAL_ERROR "SCRIPT_VM_DISPATCH must be goto or tail, not '${SCRIPT_VM_DISPATCH}'")
endif()

# ---- how big ------------------------------------------------------------------
# One switch for the trade between a small embeddable binary and top speed; each feature it decides stays an option of
# its own, so a build can pick differently.
#   Compact      the interpreters only: the smallest code, no executable pages, compact bytecode and nothing else.
#   Standard     adds the native code generators, the default.
#   Performance  adds link-time optimization, and whatever else is too big for an embedded build.
set(SCRIPT_PROFILE "Standard" CACHE STRING "Compact, Standard or Performance")
set_property(CACHE SCRIPT_PROFILE PROPERTY STRINGS Compact Standard Performance)
if(NOT SCRIPT_PROFILE MATCHES "^(Compact|Standard|Performance)$")
    message(FATAL_ERROR "SCRIPT_PROFILE must be Compact, Standard or Performance, not '${SCRIPT_PROFILE}'")
endif()
if(SCRIPT_PROFILE STREQUAL "Compact")
    set(SCRIPT_ENABLE_JIT OFF CACHE BOOL "" FORCE)
    # For size over speed, and nothing that nobody calls.
    if(NOT MSVC)
        add_compile_options(-Os)
        add_link_options($<IF:$<PLATFORM_ID:Darwin>,-Wl$<COMMA>-dead_strip,-Wl$<COMMA>--gc-sections>)
    endif()
endif()
set(SCRIPT_LTO_DEFAULT OFF)
if(SCRIPT_PROFILE MATCHES "^(Performance|Compact)$")
    set(SCRIPT_LTO_DEFAULT ON)
endif()
option(SCRIPT_JIT_ENV_OVERRIDE "Let SCRIPT_JIT in the environment set the tier of every context: for running the whole test suite against native code" OFF)
set(SCRIPT_UNICODE_PROPERTIES_DEFAULT ON)
if(SCRIPT_PROFILE STREQUAL "Compact")
    set(SCRIPT_UNICODE_PROPERTIES_DEFAULT OFF)
endif()
option(SCRIPT_UNICODE_PROPERTIES "The tables behind \\p{...} in a regular expression: 40 KB of data" ${SCRIPT_UNICODE_PROPERTIES_DEFAULT})
option(SCRIPT_INTL "Intl on the system's ICU, loaded at the first use; without ICU there, Intl is undefined" ${SCRIPT_UNICODE_PROPERTIES_DEFAULT})
option(SCRIPT_TEMPORAL "Temporal; its named time zones and its calendars other than ISO 8601 need SCRIPT_INTL and the system's ICU" ${SCRIPT_UNICODE_PROPERTIES_DEFAULT})
option(SCRIPT_ENABLE_LTO "Link-time optimization of the library and the tools" ${SCRIPT_LTO_DEFAULT})
# Profile-guided optimization, in two builds: configure with SCRIPT_PGO=generate, run tools/pgo-train.sh, then
# reconfigure the same tree with SCRIPT_PGO=use.
set(SCRIPT_PGO "" CACHE STRING "Empty, generate or use")
set(SCRIPT_PGO_DIR "${CMAKE_BINARY_DIR}/pgo-data" CACHE PATH "Where profile data is written and read")

include(cmake/ScriptLanguage.cmake)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "" FORCE)
endif()

# ---- libcore ------------------------------------------------------------------
# The allocators, the Unicode and number conversions, the page protection and the build flags are libcore's: the git
# submodule in deps/ by default, or an installed package with -DSCRIPT_LIBCORE_DIR="".
if(SCRIPT_ENABLE_ASAN AND NOT MSVC)
    set(CORE_SANITIZE "address,undefined" CACHE STRING "" FORCE)
endif()
set(SCRIPT_LIBCORE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/deps/libcore" CACHE PATH "Source directory of libcore; empty: find_package(libcore)")
if(SCRIPT_LIBCORE_DIR)
    if(NOT EXISTS "${SCRIPT_LIBCORE_DIR}/CMakeLists.txt")
        message(FATAL_ERROR "${SCRIPT_LIBCORE_DIR} is empty. Run: git submodule update --init")
    endif()
    list(APPEND CMAKE_MODULE_PATH "${SCRIPT_LIBCORE_DIR}/buildkit/cmake")
    include(CoreSanitize)   # before libcore, so that it builds with the same sanitizers
    if(NOT TARGET core::mem)
        set(CORE_BUILD_TESTS OFF CACHE BOOL "")
        add_subdirectory("${SCRIPT_LIBCORE_DIR}" libcore)
    endif()
else()
    find_package(libcore CONFIG REQUIRED)
    include(CoreSanitize)
endif()
include(CoreCompiler)

# One set of warning flags, applied to every target this project builds -- library, tests, examples and tool alike.
function(script_set_warnings target)
    # GCC counts a scoped enum's members as shadowing a namespace-scope name of the same spelling, which `TypeKind::Char`
    # next to `using Char` trips on constantly. The local form catches the shadowing that actually bites.
    core_target_defaults(${target} SHADOW_LOCAL)
    if(MSVC)
        target_compile_options(${target} PRIVATE /Zc:__cplusplus /bigobj)
    endif()
    # GCC notes that version 10.1 changed how some types are passed on arm64; all the code here is built by one compiler.
    if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
        target_compile_options(${target} PRIVATE -Wno-psabi)
    endif()
    if(NOT MSVC)
        # Compiled code reads fields of classes that are not of standard layout by their offsets, which GCC and Clang
        # support. The prelude of Lua is one literal, longer than the standard asks a compiler to take.
        target_compile_options(${target} PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-Wno-invalid-offsetof> -Wno-overlength-strings)
    endif()
    if(SCRIPT_WARNINGS_AS_ERRORS)
        target_compile_options(${target} PRIVATE $<IF:$<BOOL:${MSVC}>,/WX,-Werror>)
    endif()
endfunction()

# Whole functions and data can be dropped at link time, for anyone linking the archive with --gc-sections.
if(NOT MSVC)
    add_compile_options(-ffunction-sections -fdata-sections)
endif()

if(SCRIPT_ENABLE_LTO AND NOT MSVC)
    # GCC 13's modref analysis, across the whole program at -Os, concludes that `ctx.eval` cannot write through a reference
    # a host lambda captured, and a test shows the wrong value (tests/csharp/test_binding.cpp, hostState). No undefined
    # behavior has been found behind that, and turning the analysis off costs nothing measurable.
    # (Clang has none of these GCC options.)
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        add_compile_options(-flto)
        add_link_options(-flto)
    else()
        add_compile_options(-flto=auto -fno-fat-lto-objects -fno-ipa-modref)
        add_link_options(-flto=auto -fno-ipa-modref)
    endif()
endif()
if(SCRIPT_PGO STREQUAL "generate" AND NOT MSVC)
    add_compile_options(-fprofile-generate -fprofile-update=prefer-atomic "-fprofile-dir=${SCRIPT_PGO_DIR}")
    add_link_options(-fprofile-generate)
elseif(SCRIPT_PGO STREQUAL "use" AND NOT MSVC)
    add_compile_options(-fprofile-use -fprofile-correction -Wno-missing-profile "-fprofile-dir=${SCRIPT_PGO_DIR}")
    add_link_options(-fprofile-use)
endif()

# ---- the engines and the languages ------------------------------------------
# A language declares which engine it runs on; the engine's sources are pulled
# in once any of its languages is enabled. `script_language` records the
# choice, and the table in src/core/language.cpp follows the same options.
set(SCRIPT_CORE_SOURCES
    src/core/strings.cpp
    src/core/payload.cpp
    src/core/heap.cpp
    src/core/trace_heap.cpp
    src/core/code_region.cpp
    src/core/helpers.cpp
    src/core/stack_guard.cpp
    src/core/language.cpp
    src/core/api.cpp
)

# The C# front end's lexer, parser, checker, cloner and record expansion
# resolve the typed AST for every language that produces it (C#, C and C++): the
# checker synthesizes record members by parsing C# text, so all of it belongs
# to the engine. The C# *language* option adds only the registration.
set(SCRIPT_TYPED_SOURCES
    src/lang/csharp/checker.cpp
    src/lang/csharp/clone.cpp
    src/lang/csharp/records.cpp
    src/typed/runtime.cpp
    src/typed/numconv.cpp
    src/typed/types.cpp
    src/typed/emitter.cpp
    src/typed/object.cpp
    src/typed/vm.cpp
    src/typed/module.cpp
    src/typed/jit/jit.cpp
    src/typed/builtins/core.cpp
    src/typed/builtins/string.cpp
    src/typed/builtins/math.cpp
    src/typed/builtins/collections.cpp
    src/typed/builtins/tuples.cpp
)

set(SCRIPT_DYNAMIC_SOURCES
    src/lang/ecmascript/ast.cpp
    src/lang/ecmascript/numconv.cpp
    src/lang/ecmascript/datecalc.cpp
    src/lang/ecmascript/bigint.cpp
    src/lang/ecmascript/regexp.cpp
    src/lang/ecmascript/unicode.cpp
    src/lang/ecmascript/function_texts.cpp
    src/lang/ecmascript/lexer.cpp
    src/lang/ecmascript/parser.cpp
    src/lang/ecmascript/preparser.cpp
    src/lang/ecmascript/skim_ahead.cpp
    src/lang/ecmascript/printer.cpp
)

script_language(NAME csharp OPTION SCRIPT_LANG_CSHARP ENGINE TYPED
    SOURCES
        src/lang/csharp/csharp.cpp
        src/lang/csharp/lexer.cpp
        src/lang/csharp/parser.cpp)
script_language(NAME typescript OPTION SCRIPT_LANG_TYPESCRIPT ENGINE DYNAMIC
    SOURCES
        src/lang/typescript/erase.cpp)
script_language(NAME javascript OPTION SCRIPT_LANG_JAVASCRIPT ENGINE DYNAMIC
    SOURCES)
script_language(NAME python OPTION SCRIPT_LANG_PYTHON ENGINE DYNAMIC
    SOURCES
        src/lang/python/lexer.cpp
        src/lang/python/parser.cpp
        src/lang/python/prelude.cpp
        src/vm/python.cpp)
script_language(NAME lua OPTION SCRIPT_LANG_LUA ENGINE DYNAMIC
    SOURCES
        src/lang/lua/lexer.cpp
        src/lang/lua/parser.cpp
        src/lang/lua/lower.cpp
        src/lang/lua/prelude.cpp
        src/vm/lua.cpp)
# The type checker: what "tsc --noEmit" does, for a project (script/typecheck.hpp) and for a script before it runs.
option(SCRIPT_TYPECHECK "The type checker of TypeScript, with TypeScript's library files: 4 MB of data" ON)
# C and C++ share one front end: the lexer and parser carry a dialect flag,
# the way the ECMAScript parser does for TypeScript and JavaScript. Each
# language adds its registration; the shared sources are listed once.
set(SCRIPT_C_FAMILY_SOURCES
    src/lang/c/lexer.cpp
    src/lang/c/parser.cpp
    src/lang/c/cxx.cpp
    src/lang/c/libc.cpp
    src/lang/c/frontend.cpp
)
script_language(NAME c OPTION SCRIPT_LANG_C ENGINE TYPED
    SOURCES
        ${SCRIPT_C_FAMILY_SOURCES}
        src/lang/c/c.cpp)
script_language(NAME cpp OPTION SCRIPT_LANG_CPP ENGINE TYPED
    SOURCES
        ${SCRIPT_C_FAMILY_SOURCES}
        src/lang/cpp/cpp.cpp)

script_finish_languages()  # sets SCRIPT_ENGINE_TYPED / SCRIPT_ENGINE_DYNAMIC and SCRIPT_LANGUAGE_SOURCES

if(NOT SCRIPT_LANGUAGE_NAMES)
    message(FATAL_ERROR "libscript: every language is disabled; enable at least one SCRIPT_LANG_* option")
endif()
if(SCRIPT_ENABLE_JIT AND NOT SCRIPT_ENGINE_TYPED)
    set(SCRIPT_ENABLE_JIT OFF)
endif()

# The vm core runs the dynamic languages: it is built when one of them is.
set(SCRIPT_VM ${SCRIPT_ENGINE_DYNAMIC})
if(SCRIPT_VM)
    set(SCRIPT_VM_TIER_MAX ${SCRIPT_VM_TIERS})
    list(APPEND SCRIPT_CORE_SOURCES src/vm/vm.cpp src/vm/language.cpp src/vm/cell.cpp src/vm/collect.cpp src/vm/shape.cpp src/vm/object.cpp src/vm/property.cpp
        src/vm/validity.cpp src/vm/convert.cpp src/vm/bytecode.cpp src/vm/operators.cpp src/vm/bigint_fast.cpp
        src/vm/compiler.cpp src/vm/image.cpp src/vm/interp.cpp src/vm/builtins.cpp src/vm/builtins_symbol.cpp src/vm/builtins_more.cpp src/vm/builtins_collections.cpp src/vm/builtins_regexp.cpp src/vm/builtins_promise.cpp src/vm/builtins_date.cpp src/vm/typed.cpp src/vm/builtins_typed.cpp src/vm/builtins_proxy.cpp src/vm/builtins_shadowrealm.cpp src/vm/objmodel.cpp src/vm/builtins_direct.cpp src/vm/builtins_bytes.cpp src/vm/sort_keys.cpp src/vm/builtins_extra.cpp src/vm/builtins_script.cpp src/vm/builtins_dispose.cpp src/vm/builtins_iterator.cpp src/vm/builtins_atomics.cpp src/vm/builtins_array.cpp src/vm/builtins_typedarray.cpp src/vm/host.cpp src/vm/jit/baseline_x64.cpp src/vm/jit/opt_analysis.cpp src/vm/jit/regexp_jit.cpp)
    # SCRIPT_VM_TIERS=0 builds an interpreter only: baseline_x64.cpp and regexp_jit.cpp then compile their stand-ins, and
    # the optimizing compiler is left out. (opt_analysis.cpp plans generators.)
    # Intl: the text of intl.js goes into the library as string literals.
    if(SCRIPT_INTL)
        set(SCRIPT_INTL_JS ${CMAKE_CURRENT_BINARY_DIR}/generated/intl_js.inc)
        add_custom_command(OUTPUT ${SCRIPT_INTL_JS}
            COMMAND ${CMAKE_COMMAND} -DINPUT=${CMAKE_CURRENT_SOURCE_DIR}/src/vm/intl/intl.js -DINPUT_NAME=src/vm/intl/intl.js
                    -DOUTPUT=${SCRIPT_INTL_JS} -DNAME=kIntlJs -DMODULE=1 -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/EmbedText.cmake
            DEPENDS src/vm/intl/intl.js cmake/EmbedText.cmake VERBATIM)
        list(APPEND SCRIPT_CORE_SOURCES src/vm/builtins_intl.cpp src/vm/intl/natives.cpp
            src/vm/intl/relative.cpp ${SCRIPT_INTL_JS})
    endif()
    # Temporal: the text of its files goes into the library the same way.
    if(SCRIPT_TEMPORAL)
        set(SCRIPT_TEMPORAL_JS ${CMAKE_CURRENT_BINARY_DIR}/generated/temporal_js.inc)
        add_custom_command(OUTPUT ${SCRIPT_TEMPORAL_JS}
            COMMAND ${CMAKE_COMMAND} -DINPUT=${CMAKE_CURRENT_SOURCE_DIR}/src/vm/temporal/temporal.js
                    -DINPUT2=${CMAKE_CURRENT_SOURCE_DIR}/src/vm/temporal/temporal_calendar.js
                    -DINPUT3=${CMAKE_CURRENT_SOURCE_DIR}/src/vm/temporal/temporal_types.js -DINPUT_NAME=src/vm/temporal
                    -DOUTPUT=${SCRIPT_TEMPORAL_JS} -DNAME=kTemporalJs -DMODULE=1 -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/EmbedText.cmake
            DEPENDS src/vm/temporal/temporal.js src/vm/temporal/temporal_calendar.js src/vm/temporal/temporal_types.js cmake/EmbedText.cmake VERBATIM)
        list(APPEND SCRIPT_CORE_SOURCES src/vm/builtins_temporal.cpp ${SCRIPT_TEMPORAL_JS})
    endif()
    if(SCRIPT_VM_TIERS GREATER 0)
        list(APPEND SCRIPT_CORE_SOURCES src/vm/jit/ssa_build.cpp src/vm/jit/graph_front.cpp src/vm/jit/graph_opt.cpp src/vm/jit/graph_sums.cpp src/vm/jit/graph_address.cpp src/vm/jit/graph_alloc.cpp
            src/vm/jit/merge_inline.cpp src/vm/jit/self_inline.cpp src/vm/jit/gen_step.cpp src/vm/jit/site_stubs.cpp src/vm/jit/text_stubs.cpp src/vm/jit/site_facts.cpp
            src/vm/jit/graph_lower.cpp src/vm/jit/graph_emit.cpp src/vm/jit/raw_x64.cpp)
    endif()
else()
    set(SCRIPT_VM_TIER_MAX 0)
endif()
if(SCRIPT_VM_DISPATCH STREQUAL "tail")
    set(SCRIPT_VM_DISPATCH_TAIL_01 1)
else()
    set(SCRIPT_VM_DISPATCH_TAIL_01 0)
endif()

set(SCRIPT_SOURCES ${SCRIPT_CORE_SOURCES} ${SCRIPT_LANGUAGE_SOURCES})
if(SCRIPT_ENGINE_TYPED)
    list(APPEND SCRIPT_SOURCES ${SCRIPT_TYPED_SOURCES})
endif()
if(SCRIPT_ENGINE_DYNAMIC)
    list(APPEND SCRIPT_SOURCES ${SCRIPT_DYNAMIC_SOURCES})
endif()

if(NOT SCRIPT_LANG_TYPESCRIPT)
    set(SCRIPT_TYPECHECK OFF)
endif()
if(SCRIPT_TYPECHECK)
    set(SCRIPT_TS_LIBS ${CMAKE_CURRENT_BINARY_DIR}/generated/ts_libs.inc)
    file(GLOB SCRIPT_TS_LIB_FILES CONFIGURE_DEPENDS third_party/typescript/lib/lib*.d.ts)
    if(NOT CMAKE_CROSSCOMPILING)
        # A program of this build writes them without their comments.
        add_executable(script_embed_ts_libs tools/embed_ts_libs.cpp)
        list(SORT SCRIPT_TS_LIB_FILES)
        string(REPLACE ";" "\n" SCRIPT_TS_LIB_LIST "${SCRIPT_TS_LIB_FILES}")
        file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/generated/ts_libs.txt "${SCRIPT_TS_LIB_LIST}\n")
        add_custom_command(OUTPUT ${SCRIPT_TS_LIBS}
            COMMAND script_embed_ts_libs ${CMAKE_CURRENT_BINARY_DIR}/generated/ts_libs.txt ${SCRIPT_TS_LIBS}
            DEPENDS script_embed_ts_libs ${SCRIPT_TS_LIB_FILES} VERBATIM)
    else()
        add_custom_command(OUTPUT ${SCRIPT_TS_LIBS}
            COMMAND ${CMAKE_COMMAND} -DDIR=${CMAKE_CURRENT_SOURCE_DIR}/third_party/typescript/lib -DOUTPUT=${SCRIPT_TS_LIBS}
                    -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/EmbedTsLibs.cmake
            DEPENDS ${SCRIPT_TS_LIB_FILES} cmake/EmbedTsLibs.cmake VERBATIM)
    endif()
    list(APPEND SCRIPT_SOURCES ${SCRIPT_TS_LIBS}
        src/lang/typescript/tsc/access.cpp
        src/lang/typescript/tsc/binder.cpp
        src/lang/typescript/tsc/calls.cpp
        src/lang/typescript/tsc/check.cpp
        src/lang/typescript/tsc/command.cpp
        src/lang/typescript/tsc/config.cpp
        src/lang/typescript/tsc/contextual.cpp
        src/lang/typescript/tsc/declaration_types.cpp
        src/lang/typescript/tsc/declarations.cpp
        src/lang/typescript/tsc/declared.cpp
        src/lang/typescript/tsc/declared2.cpp
        src/lang/typescript/tsc/erase.cpp
        src/lang/typescript/tsc/expressions.cpp
        src/lang/typescript/tsc/flow.cpp
        src/lang/typescript/tsc/functions.cpp
        src/lang/typescript/tsc/grammar.cpp
        src/lang/typescript/tsc/grammar_regexp.cpp
        src/lang/typescript/tsc/inference.cpp
        src/lang/typescript/tsc/instantiate.cpp
        src/lang/typescript/tsc/jsdoc.cpp
        src/lang/typescript/tsc/jsx.cpp
        src/lang/typescript/tsc/libs.cpp
        src/lang/typescript/tsc/mapper.cpp
        src/lang/typescript/tsc/module_specifiers.cpp
        src/lang/typescript/tsc/options.cpp
        src/lang/typescript/tsc/parser.cpp
        src/lang/typescript/tsc/parser_statements.cpp
        src/lang/typescript/tsc/paths.cpp
        src/lang/typescript/tsc/printing.cpp
        src/lang/typescript/tsc/program.cpp
        src/lang/typescript/tsc/relations.cpp
        src/lang/typescript/tsc/relations2.cpp
        src/lang/typescript/tsc/report.cpp
        src/lang/typescript/tsc/resolver.cpp
        src/lang/typescript/tsc/scanner.cpp
        src/lang/typescript/tsc/single.cpp
        src/lang/typescript/tsc/statements.cpp
        src/lang/typescript/tsc/statements2.cpp
        src/lang/typescript/tsc/symbols.cpp
        src/lang/typescript/tsc/symbols2.cpp
        src/lang/typescript/tsc/syntax.cpp
        src/lang/typescript/tsc/typenodes.cpp
        src/lang/typescript/tsc/utilities.cpp
        src/lang/typescript/tsc/verify.cpp)
endif()

# The code generators, and the whole optimizing tier with them: a build without them has interpreters and nothing else.
if(SCRIPT_ENGINE_TYPED AND SCRIPT_ENABLE_JIT)
    list(APPEND SCRIPT_SOURCES
        src/typed/jit/lower.cpp
        src/typed/jit/optimize.cpp
        src/typed/jit/regalloc.cpp
        src/typed/jit/jit_runtime.cpp
        src/typed/jit/jit_arm64.cpp
        src/typed/jit/jit_stubs_arm64.cpp
        src/typed/jit/jit_x64.cpp
        src/typed/jit/jit_stubs_x64.cpp)
    set_source_files_properties(src/typed/jit/jit_stubs_arm64.cpp src/typed/jit/jit_stubs_x64.cpp
                                PROPERTIES COMPILE_OPTIONS "-fno-lto")
endif()

# Date arithmetic is the language's own: each multiplication and each addition is rounded, never fused into one step.
if(NOT MSVC)
    set_source_files_properties(src/lang/ecmascript/datecalc.cpp PROPERTIES COMPILE_OPTIONS "-ffp-contract=off")
endif()

# ---- the generated configuration header ---------------------------------------
foreach(flag SCRIPT_LANG_CSHARP SCRIPT_LANG_TYPESCRIPT SCRIPT_LANG_JAVASCRIPT
             SCRIPT_LANG_PYTHON SCRIPT_LANG_C SCRIPT_LANG_CPP SCRIPT_LANG_LUA SCRIPT_ENGINE_TYPED
             SCRIPT_ENGINE_DYNAMIC SCRIPT_TYPECHECK SCRIPT_ENABLE_JIT SCRIPT_UNICODE_PROPERTIES SCRIPT_INTL SCRIPT_TEMPORAL SCRIPT_VM)
    if(${flag})
        set(${flag}_01 1)
    else()
        set(${flag}_01 0)
    endif()
endforeach()
configure_file(include/script/config.hpp.in ${CMAKE_CURRENT_BINARY_DIR}/include/script/config.hpp @ONLY)

# ---- the library -------------------------------------------------------------
if(SCRIPT_BUILD_SHARED)
    set(SCRIPT_LIBRARY_KIND SHARED)
else()
    set(SCRIPT_LIBRARY_KIND STATIC)
endif()

add_library(script ${SCRIPT_LIBRARY_KIND} ${SCRIPT_SOURCES})
add_library(script::script ALIAS script)

target_include_directories(script
    PUBLIC  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
            $<BUILD_INTERFACE:${CMAKE_CURRENT_BINARY_DIR}/include>
            $<INSTALL_INTERFACE:include>
)
target_compile_features(script PUBLIC cxx_std_17)

# The host architecture the code generators target. Kept out of the sources so
# a cross build reports the target, not the builder.
if(CMAKE_SYSTEM_PROCESSOR MATCHES "aarch64|arm64|ARM64")
    target_compile_definitions(script PRIVATE SCRIPT_ARCH_ARM64=1)
elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64|amd64")
    target_compile_definitions(script PRIVATE SCRIPT_ARCH_X64=1)
endif()

if(SCRIPT_JIT_ENV_OVERRIDE)
    target_compile_definitions(script PRIVATE SCRIPT_JIT_ENV_OVERRIDE=1)
endif()
# clang-cl: the 128-bit division of __int128 is in compiler-rt's builtins, which lld-link does not add by itself.
if(MSVC AND CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
    execute_process(COMMAND "${CMAKE_CXX_COMPILER}" /clang:--rtlib=compiler-rt /clang:-print-libgcc-file-name
                    OUTPUT_VARIABLE SCRIPT_CLANG_BUILTINS OUTPUT_STRIP_TRAILING_WHITESPACE)
    target_link_libraries(script PUBLIC "${SCRIPT_CLANG_BUILTINS}")
endif()
if(MSVC)
    target_compile_definitions(script PRIVATE _CRT_SECURE_NO_WARNINGS NOMINMAX WIN32_LEAN_AND_MEAN)
endif()
script_set_warnings(script)

find_package(Threads REQUIRED)
# Public because a static archive needs them at the final link; the public headers do not include them. An installed
# package gets them from cmake/scriptConfig.cmake.in, as libcore's own targets rather than this build's aliases.
target_link_libraries(script PUBLIC Threads::Threads
    $<BUILD_INTERFACE:core::mem> $<BUILD_INTERFACE:core::sys> $<BUILD_INTERFACE:core::base>)
if(SCRIPT_TYPECHECK OR (SCRIPT_VM AND (SCRIPT_INTL OR SCRIPT_TEMPORAL)))
    target_include_directories(script PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/generated)
endif()
if(SCRIPT_VM AND SCRIPT_INTL)
    target_link_libraries(script PUBLIC ${CMAKE_DL_LIBS})
endif()
# Header-only use: JSON escaping.
target_include_directories(script PRIVATE $<TARGET_PROPERTY:core::json,INTERFACE_INCLUDE_DIRECTORIES>)

set_target_properties(script PROPERTIES
    VERSION ${PROJECT_VERSION}
    SOVERSION ${PROJECT_VERSION_MAJOR}
    OUTPUT_NAME script
    POSITION_INDEPENDENT_CODE ON
)

message(STATUS "libscript: languages ${SCRIPT_LANGUAGE_NAMES}; typed engine ${SCRIPT_ENGINE_TYPED}; profile ${SCRIPT_PROFILE}; vm core ${SCRIPT_VM} (tiers ${SCRIPT_VM_TIER_MAX}); typed jit ${SCRIPT_ENABLE_JIT}; lto ${SCRIPT_ENABLE_LTO}")

# ---- the rest ----------------------------------------------------------------
include(GNUInstallDirs)
include(CMakePackageConfigHelpers)
configure_package_config_file(cmake/scriptConfig.cmake.in
    ${CMAKE_CURRENT_BINARY_DIR}/scriptConfig.cmake
    INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/script)
write_basic_package_version_file(${CMAKE_CURRENT_BINARY_DIR}/scriptConfigVersion.cmake
    VERSION ${PROJECT_VERSION} COMPATIBILITY SameMajorVersion)

if(NOT SCRIPT_LIBCORE_DIR AND (SCRIPT_BUILD_TESTS OR SCRIPT_BUILD_BENCHMARKS))
    message(FATAL_ERROR "the tests and benchmarks use libcore's test harness: point SCRIPT_LIBCORE_DIR at a checkout, or turn them off")
endif()
if(SCRIPT_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()
if(SCRIPT_BUILD_EXAMPLES)
    add_subdirectory(examples)
endif()
if(SCRIPT_BUILD_TOOLS)
    add_subdirectory(tools)
endif()
if(SCRIPT_BUILD_BENCHMARKS)
    add_subdirectory(bench)
endif()

install(TARGETS script EXPORT script-targets
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
install(DIRECTORY include/script DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
    PATTERN "internal" EXCLUDE
    PATTERN "config.hpp.in" EXCLUDE)
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/include/script/config.hpp
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/script)
install(EXPORT script-targets NAMESPACE script:: DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/script)
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/scriptConfig.cmake
              ${CMAKE_CURRENT_BINARY_DIR}/scriptConfigVersion.cmake
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/script)
