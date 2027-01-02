#license
# nast を単体で建てる。brgen 本体の CMake からは独立していて、ここだけを
# configure できる。本体は C++20 で組んであるが nast は C++23 を要る。
#
#   cmake -S src/core/nast -B src/core/nast/build/cmake -G Ninja
#   cmake --build src/core/nast/build/cmake
#
# 生成 (nodes.h / nast_wire.bgn / nast_wire_conv.hpp) は build 時に走る。
# nast_wire.hpp だけは brgen 本体の src2json / json2cpp2 を要るので、
# 建っていれば作り直し、無ければ既存のものを使う。
#
# ソースが増えたらここに足す。glob は使わない — ファイルを足したときに
# configure し直す必要があるかどうかが、書いてある内容から判らなくなるため。
cmake_minimum_required(VERSION 3.26)
project(nast CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Debug CACHE STRING "" FORCE)
endif()

# 並列数を絞る。既定 (全コア) だとこのマシンは熱で周波数が落ち、画面も
# 固まる。上げたいときは -DNAST_BUILD_PARALLEL=<n> か、
# cmake --build ... -j <n> で明示する。
set(NAST_BUILD_PARALLEL "4" CACHE STRING "parallel compile jobs")
if(NAST_BUILD_PARALLEL)
    set_property(GLOBAL PROPERTY JOB_POOLS nast_compile=${NAST_BUILD_PARALLEL})
    set(CMAKE_JOB_POOL_COMPILE nast_compile)
    set(CMAKE_JOB_POOL_LINK nast_compile)
endif()

# デバッグ情報は既定で出さない。Debug の既定 (-g -gcodeview) だと
# 実行ファイル 1 本につき 45-60MB の pdb を作り、そのリンクだけで 20 秒近く
# かかる。ライブラリを 1 つ触ると全ツールがリンクし直されるので、
# 書いて測る回転がそのぶん止まる。デバッガに乗せたいときだけ
# -DNAST_DEBUG_INFO=ON。
option(NAST_DEBUG_INFO "emit debug info (large pdb, slow link)" OFF)
if(NAST_DEBUG_INFO)
    # clang++ をドライバにすると、CMake はコンパイルに -g -gcodeview を
    # 入れるだけでリンカには何も渡さない。lld-link / link.exe は /DEBUG が
    # 無いと pdb を作らず、実行ファイルからも参照しないので、デバッガが
    # シンボルを見つけられない (ブレークポイントが刺さらない)。
    if(WIN32)
        add_link_options("-Xlinker" "/DEBUG")
    endif()
endif()
if(NOT NAST_DEBUG_INFO)
    # Windows の clang 向けに CMake が入れる -g -gcodeview を、構成ごとの
    # フラグ変数から抜く。後ろに -g0 を足すやり方でも消えるが、コマンドに
    # 矛盾したフラグが並ぶので取り除くほうにする。
    foreach(cfg DEBUG RELWITHDEBINFO RELEASE MINSIZEREL)
        set(_v "CMAKE_CXX_FLAGS_${cfg}")
        if(DEFINED ${_v})
            string(REGEX REPLACE "(^| )-g(codeview)?( |$)" " " ${_v} "${${_v}}")
            string(REGEX REPLACE "(^| )/(Zi|ZI|Z7)( |$)" " " ${_v} "${${_v}}")
            string(STRIP "${${_v}}" ${_v})
        endif()
    endforeach()
    # Windows では -g -gcodeview がフラグ変数ではなく
    # CMAKE_MSVC_DEBUG_INFORMATION_FORMAT (既定 = Embedded/ProgramDatabase)
    # から来る。空にすると出なくなる。
    set(CMAKE_MSVC_DEBUG_INFORMATION_FORMAT "")
endif()

set(NAST_DIR "${CMAKE_CURRENT_SOURCE_DIR}")
get_filename_component(REPO_ROOT "${NAST_DIR}/../../.." ABSOLUTE)
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

find_package(Python3 COMPONENTS Interpreter REQUIRED)

# ---- futils --------------------------------------------------------------
# build.py と同じ順で探す: FUTILS_DIR (cache か環境変数) -> <repo>/utils ->
# rebrgen/build_config.json。ヘッダの在処で判定する。
function(nast_probe_futils root out_var)
    if(root AND EXISTS "${root}/src/include/json/stringer.h")
        set(${out_var} "${root}" PARENT_SCOPE)
    endif()
endfunction()

if(NOT FUTILS_DIR)
    nast_probe_futils("$ENV{FUTILS_DIR}" FUTILS_DIR)
endif()
if(NOT FUTILS_DIR)
    nast_probe_futils("${REPO_ROOT}/utils" FUTILS_DIR)
endif()
if(NOT FUTILS_DIR AND EXISTS "${REPO_ROOT}/rebrgen/build_config.json")
    file(READ "${REPO_ROOT}/rebrgen/build_config.json" _cfg)
    string(JSON _cfg_futils ERROR_VARIABLE _ignored GET "${_cfg}" FUTILS_DIR)
    nast_probe_futils("${_cfg_futils}" FUTILS_DIR)
endif()
if(NOT FUTILS_DIR)
    message(FATAL_ERROR "futils not found. set -DFUTILS_DIR=<dir> or FUTILS_DIR env")
endif()
message(STATUS "nast: futils at ${FUTILS_DIR}")

# ライブラリ本体は built/<mode>/<type>/lib にある。mode は futils 側の
# FUTILS_BUILD_MODE で、shared 以外 (freestanding-static / kernel / gcc /
# wasm-em) はそれぞれ別用途の成果物なので混ぜない。ここは shared だけを見る。
# 別の場所を使いたいときは -DFUTILS_LIB=<path> で直に渡す。
# emscripten (Web Playground 用の wasm) では wasm-em の静的ライブラリを使う。
set(FUTILS_BUILD_TYPE "Debug" CACHE STRING "futils build type to link against")
if(EMSCRIPTEN)
    set(_futils_mode "wasm-em")
else()
    set(_futils_mode "shared")
endif()
find_library(FUTILS_LIB
    NAMES futils libfutils
    PATHS "${FUTILS_DIR}/built/${_futils_mode}/${FUTILS_BUILD_TYPE}/lib"
    NO_DEFAULT_PATH NO_CMAKE_FIND_ROOT_PATH REQUIRED)
message(STATUS "nast: futils lib ${FUTILS_LIB}")

add_library(futils_imported INTERFACE)
target_include_directories(futils_imported INTERFACE "${FUTILS_DIR}/src/include")
target_link_libraries(futils_imported INTERFACE "${FUTILS_LIB}")
if(MSVC OR (WIN32 AND CMAKE_CXX_COMPILER_ID MATCHES "Clang"))
    # shared の futils は dll のデバッグ実行時と組んである。合わせないと
    # 実行時ライブラリが二重になってリンクが割れる。
    target_compile_options(futils_imported INTERFACE "-fms-runtime-lib=dll_dbg")
endif()

# ---- 生成 ---------------------------------------------------------------
# nodes.json -> node/nodes.h と lsp の nast_nodes.ts
set(NODES_JSON "${NAST_DIR}/node/nodes.json")
set(NODES_H "${NAST_DIR}/node/nodes.h")
set(NAST_NODES_TS "${REPO_ROOT}/lsp/server/src/nast_nodes.ts")
file(GLOB NODEGEN_SRC "${NAST_DIR}/gen/*.py")
add_custom_command(
    OUTPUT "${NODES_H}" "${NAST_NODES_TS}"
    COMMAND Python3::Interpreter "${NAST_DIR}/nodegen.py"
    DEPENDS "${NODES_JSON}" "${NAST_DIR}/nodegen.py" ${NODEGEN_SRC}
    COMMENT "nodegen: node/nodes.h + lsp nast_nodes.ts"
    VERBATIM)

# nodes.json -> wire/nast_wire.bgn と wire/nast_wire_conv.hpp
set(WIRE_BGN "${NAST_DIR}/wire/nast_wire.bgn")
set(WIRE_CONV "${NAST_DIR}/wire/nast_wire_conv.hpp")
add_custom_command(
    OUTPUT "${WIRE_BGN}" "${WIRE_CONV}"
    COMMAND Python3::Interpreter "${NAST_DIR}/wiregen.py"
    DEPENDS "${NODES_JSON}" "${NAST_DIR}/wiregen.py"
    COMMENT "wiregen: wire/nast_wire.bgn + nast_wire_conv.hpp"
    VERBATIM)

# nast_wire.bgn -> nast_wire.hpp。brgen 本体のツールを要るので、
# 建っていなければ既存のものを残す (build.py と同じ扱い)。
set(WIRE_HPP "${NAST_DIR}/wire/nast_wire.hpp")
if(WIN32)
    set(_exe ".exe")
else()
    set(_exe "")
endif()
set(SRC2JSON "${REPO_ROOT}/tool/src2json${_exe}")
set(JSON2CPP2 "${REPO_ROOT}/tool/json2cpp2${_exe}")
if(EXISTS "${SRC2JSON}" AND EXISTS "${JSON2CPP2}")
    set(WIRE_JSON "${REPO_ROOT}/ignore/nast/nast_wire.json")
    add_custom_command(
        OUTPUT "${WIRE_HPP}"
        COMMAND ${CMAKE_COMMAND} -E make_directory "${REPO_ROOT}/ignore/nast"
        COMMAND ${CMAKE_COMMAND} -E env "${SRC2JSON}" "${WIRE_BGN}" > "${WIRE_JSON}"
        COMMAND ${CMAKE_COMMAND} -E env "${JSON2CPP2}" -f "${WIRE_JSON}" --use-error > "${WIRE_HPP}"
        DEPENDS "${WIRE_BGN}" "${SRC2JSON}" "${JSON2CPP2}"
        COMMENT "json2cpp2: wire/nast_wire.hpp"
        VERBATIM)
else()
    message(STATUS "nast: src2json/json2cpp2 not built; keeping wire/nast_wire.hpp as is")
endif()

add_custom_target(nast_generate DEPENDS "${NODES_H}" "${WIRE_CONV}" "${WIRE_HPP}")

# ---- ライブラリ ----------------------------------------------------------
# 木を組む段と解析の段。ツールはこれをリンクする。
add_library(nast_core STATIC
    "parse/parse.cpp"
    "parse/stream.cpp"
    "parse/unparse.cpp"
    "node/compare.cpp"
    "lowering/available.cpp"
    "lowering/bit_group.cpp"
    "lowering/codec.cpp"
    "lowering/conditional.cpp"
    "lowering/endian_variable.cpp"
    "lowering/enum_defined.cpp"
    "lowering/implicit_int.cpp"
    "lowering/field_io.cpp"
    "lowering/follow.cpp"
    "lowering/from_bytes.cpp"
    "lowering/int_bytes.cpp"
    "lowering/lowering.cpp"
    "lowering/match_to_if.cpp"
    "lowering/offset_range.cpp"
    "lowering/peek.cpp"
    "lowering/predicate.cpp"
    "lowering/self_ref.cpp"
    "lowering/stream_io.cpp"
    "lowering/union_shape.cpp"
    "bind/endian_scope.cpp"
    "bind/evaluator.cpp"
    "bind/import_resolver.cpp"
    "bind/monomorphize.cpp"
    "bind/pipeline.cpp"
    "bind/receiver.cpp"
    "bind/requires.cpp"
    "bind/scope_resolver.cpp"
    "bind/test_check.cpp"
    "bind/type_size.cpp"
    "bind/typer.cpp"
    "bind/union_layout.cpp"
    "bind/value_check.cpp"
    "bind/unused_check.cpp"
    "query/filter.cpp"
    "query/lower_view.cpp"
    "query/session.cpp"
)
add_dependencies(nast_core nast_generate)
target_include_directories(nast_core PUBLIC "${NAST_DIR}" "${REPO_ROOT}/src")
target_link_libraries(nast_core PUBLIC futils_imported)

# 中間表現を印字する道具 (Web Playground の nast-ir)。probe の各モードを使う。
set(NAST_IR_SOURCES
    "tool/ir.cpp"
    "tool/probe/size.cpp"
    "tool/probe/endian.cpp"
    "tool/probe/lower.cpp"
    "tool/probe/bits.cpp"
)

# ---- wasm (Web Playground) -----------------------------------------------
# emscripten で組むときはバックエンドだけを建てる。道具・計測・試験は手元で
# 走らせるものなので wasm にしない。出力は ES module の factory
# (web/dev の EmWorkContext が読む形、rebrgen の web ビルドと同じフラグ)。
if(EMSCRIPTEN)
    add_link_options(
        "-sENVIRONMENT=worker,node" "-sINVOKE_RUN=0" "-sMODULARIZE=1" "-sEXPORT_ES6=1"
        "-sEXIT_RUNTIME=0" "-sEXPORTED_RUNTIME_METHODS=[ccall,cwrap,FS]"
        "-sALLOW_MEMORY_GROWTH=1" "-sSTACK_SIZE=16777216")
    add_executable(nast2go "backends/go/main.cpp")
    target_link_libraries(nast2go PRIVATE nast_core)
    add_executable(nast2ts "backends/ts/main.cpp")
    target_link_libraries(nast2ts PRIVATE nast_core)
    add_executable(nast2kaitai "backends/kaitai/main.cpp")
    target_link_libraries(nast2kaitai PRIVATE nast_core)
    add_executable(nast2wirespec "backends/wirespec/main.cpp")
    target_link_libraries(nast2wirespec PRIVATE nast_core)
    add_executable(nast2ir ${NAST_IR_SOURCES})
    target_link_libraries(nast2ir PRIVATE nast_core)
    # install 先 (既定 build/web/bin) を web/dev/src/lib/nast に写すのは
    # CI の役目。js と wasm は対で要る。
    install(FILES "$<TARGET_FILE:nast2go>" "$<TARGET_FILE_DIR:nast2go>/nast2go.wasm"
                  "$<TARGET_FILE:nast2ts>" "$<TARGET_FILE_DIR:nast2ts>/nast2ts.wasm"
                  "$<TARGET_FILE:nast2kaitai>" "$<TARGET_FILE_DIR:nast2kaitai>/nast2kaitai.wasm"
                  "$<TARGET_FILE:nast2wirespec>" "$<TARGET_FILE_DIR:nast2wirespec>/nast2wirespec.wasm"
                  "$<TARGET_FILE:nast2ir>" "$<TARGET_FILE_DIR:nast2ir>/nast2ir.wasm" DESTINATION .)
    return()
endif()

# ---- ツール --------------------------------------------------------------
# 木を見て回るための道具。tool/ が道具、bench/ が計測、test/ が試験で、
# 箱は「何のためか」で分かれている。
foreach(tool corpus dump backend query wrap_tests)
    add_executable(nast_${tool} "tool/${tool}.cpp")
    target_link_libraries(nast_${tool} PRIVATE nast_core)
endforeach()

# probe だけ入り口 1 つに対してモードが 4 つある。覚える名前を増やさずに、
# 木を見て何が見られるか分かるように、ソースはモードごとに分けてある。
add_executable(nast_probe
    "tool/probe/probe.cpp"
    "tool/probe/size.cpp"
    "tool/probe/endian.cpp"
    "tool/probe/lower.cpp"
    "tool/probe/bits.cpp"
)
target_link_libraries(nast_probe PRIVATE nast_core)

# ---- バックエンド ----
# newbackend.py が足す。ここに並んだものが nast2<lang> として建つ。
add_executable(nast2kaitai "backends/kaitai/main.cpp")
target_link_libraries(nast2kaitai PRIVATE nast_core)
add_executable(nast2wirespec "backends/wirespec/main.cpp")
target_link_libraries(nast2wirespec PRIVATE nast_core)
add_executable(nast2go "backends/go/main.cpp")
target_link_libraries(nast2go PRIVATE nast_core)
add_executable(nast2ts "backends/ts/main.cpp")
target_link_libraries(nast2ts PRIVATE nast_core)
add_executable(nast2ir ${NAST_IR_SOURCES})
target_link_libraries(nast2ir PRIVATE nast_core)

# ---- 計測 ----------------------------------------------------------------
foreach(b coverage fn_fallible lex_split parse_split token_cost)
    add_executable(nast_${b} "bench/${b}.cpp")
    target_link_libraries(nast_${b} PRIVATE nast_core)
endforeach()

# ---- テスト --------------------------------------------------------------
# nast_test はヘッダだけで足りるが、compare.cpp の実体は要る。
add_executable(nast_test "test/test.cpp" "node/compare.cpp")
target_include_directories(nast_test PRIVATE "${NAST_DIR}" "${REPO_ROOT}/src")
target_link_libraries(nast_test PRIVATE futils_imported)
target_compile_definitions(nast_test PRIVATE NAST_TEST_WITH_JSON NAST_TEST_WITH_JSON_PARSE)
add_dependencies(nast_test nast_generate)

# backend/precedence.hpp の判定。ヘッダだけを使う (nodes.h の生成は要る)。
add_executable(nast_precedence_test "test/precedence_test.cpp")
target_include_directories(nast_precedence_test PRIVATE "${NAST_DIR}" "${REPO_ROOT}/src")
target_link_libraries(nast_precedence_test PRIVATE futils_imported)
add_dependencies(nast_precedence_test nast_generate)

foreach(t unparse_test wire_test pipeline_test)
    add_executable(nast_${t} "test/${t}.cpp")
    target_link_libraries(nast_${t} PRIVATE nast_core)
endforeach()

enable_testing()
add_test(NAME nast_unit COMMAND nast_test)
add_test(NAME nast_precedence COMMAND nast_precedence_test)

# example/ の実フォーマットに加えて、testdata/ の確認用も往復に乗せる。
# あちらは「この構文がこう解けること」を目で見るために書いたものだが、
# 目で見た後は往復が守ってくれる側に置く。
file(GLOB_RECURSE NAST_CORPUS "${REPO_ROOT}/example/*.bgn" "${NAST_DIR}/testdata/*.bgn")
if(NAST_CORPUS)
    # 構文エラーを含む入力が 3 つあるので、corpus は戻り値を見ない
    # (数え上げが目的で、落ちないことだけ確かめる)。
    add_test(NAME nast_wire_roundtrip COMMAND nast_wire_test ${NAST_CORPUS})
    add_test(NAME nast_unparse_roundtrip COMMAND nast_unparse_test ${NAST_CORPUS})
endif()

# 解析 / lowering / 条件式。期待値は test/pipeline_test.cpp に直に書いてある。
add_test(NAME nast_pipeline COMMAND nast_pipeline_test "${NAST_DIR}/testdata")

# nast2go が整数の要る所に来た format の値を理由つきで断ること。
if(TARGET nast2go)
    add_test(NAME nast2go_refuse_format_value
             COMMAND ${CMAKE_COMMAND} -DNAST2GO=$<TARGET_FILE:nast2go>
                     -DINPUT=${NAST_DIR}/testdata/format_value.bgn
                     -P ${NAST_DIR}/backends/go/refuse_test.cmake)
endif()
if(TARGET nast2ts)
    add_test(NAME nast2ts_refuse_format_value
             COMMAND ${CMAKE_COMMAND} -DNAST2TS=$<TARGET_FILE:nast2ts>
                     -DINPUT=${NAST_DIR}/testdata/format_value.bgn
                     -P ${NAST_DIR}/backends/ts/refuse_test.cmake)
endif()

# nast2kaitai が .ksy に書けない形を場所つきで断ることと、入口の format の選び方 (ADR 0078)。
if(TARGET nast2kaitai)
    add_test(NAME nast2kaitai_refused
             COMMAND Python3::Interpreter ${NAST_DIR}/test/declarative_refused_test.py $<TARGET_FILE:nast2kaitai>
                     ${NAST_DIR}/testdata/kaitai/refused.bgn)
endif()

# nast2wirespec が .wspec に書けない形を断ることと、wirespec 0.4.2 の誤りを避けた書き方 (ADR 0080)。
if(TARGET nast2wirespec)
    add_test(NAME nast2wirespec_refused
             COMMAND Python3::Interpreter ${NAST_DIR}/test/declarative_refused_test.py $<TARGET_FILE:nast2wirespec>
                     ${NAST_DIR}/testdata/wirespec/refused.bgn)
endif()

# size_t が 32 bit の生成器でも、大きい固定長を切らないこと。
foreach(backend nast2go nast2ts)
    add_test(NAME ${backend}_large_lengths
             COMMAND Python3::Interpreter ${NAST_DIR}/test/large_lengths_test.py $<TARGET_FILE:${backend}>
                     ${NAST_DIR}/testdata/large_lengths.bgn)
endforeach()
add_test(NAME nast2ir_large_lengths
         COMMAND Python3::Interpreter ${NAST_DIR}/test/large_lengths_test.py ir $<TARGET_FILE:nast2ir>
                 ${NAST_DIR}/testdata/large_lengths.bgn)

# 値を捨てている式の warning と、その呼び出しが生成した code に残ること。
foreach(backend nast2go nast2ts)
    add_test(NAME ${backend}_unused
             COMMAND Python3::Interpreter ${NAST_DIR}/test/unused_test.py $<TARGET_FILE:${backend}>
                     ${NAST_DIR}/testdata/unused.bgn)
endforeach()

# 型に入らない enum の値、いつも偽になる available()、宣言の無い名前を、場所つきで断ること。
foreach(backend nast2go nast2ts)
    add_test(NAME ${backend}_refused_values
             COMMAND Python3::Interpreter ${NAST_DIR}/test/refused_values_test.py $<TARGET_FILE:${backend}>
                     ${NAST_DIR}/testdata/refused_values.bgn)
    add_test(NAME ${backend}_undefined_names
             COMMAND Python3::Interpreter ${NAST_DIR}/test/refused_values_test.py $<TARGET_FILE:${backend}>
                     ${NAST_DIR}/testdata/undefined/undefined_names.bgn)
endforeach()

# 展開できない generic format を、場所つきで断ること。
foreach(backend nast2go nast2ts)
    add_test(NAME ${backend}_refused_generics
             COMMAND Python3::Interpreter ${NAST_DIR}/test/refused_generics_test.py $<TARGET_FILE:${backend}>
                     ${NAST_DIR}/testdata/generics)
endforeach()

# 文の終わり (`return  # comment` など)。src2json の test と同じ script を、こちらの parser で流す。
add_test(NAME nast_statement_end
         COMMAND Python3::Interpreter ${NAST_DIR}/../../test/core/statement_end_test.py $<TARGET_FILE:nast_dump>)

# 言語内テストを、test を知らない経路で流せる形へ包む道具。
add_test(NAME nast_wrap_tests
         COMMAND Python3::Interpreter ${NAST_DIR}/test/wrap_tests_test.py $<TARGET_FILE:nast_wrap_tests>
                 ${NAST_DIR}/testdata/tests)

# ビット群の field の値を参照実装と比べる。生成した code を動かすので go / node が要る。
# 無ければ warning を出して登録しない。CI では、試験が黙って減らないように ON にする。
option(NAST_REQUIRE_VALUE_TESTS "fail to configure when go or node is not found" OFF)
if(NAST_REQUIRE_VALUE_TESTS)
    set(NAST_MISSING_RUNTIME FATAL_ERROR)
else()
    set(NAST_MISSING_RUNTIME WARNING)
endif()
find_program(NAST_GO go)
find_program(NAST_NODE node)
if(NAST_GO)
    add_test(NAME nast2go_bit_values
             COMMAND Python3::Interpreter ${NAST_DIR}/test/bit_values_test.py go $<TARGET_FILE:nast2go>
                     ${NAST_DIR}/testdata/bit_values.bgn)
    add_test(NAME nast2go_local_names
             COMMAND Python3::Interpreter ${NAST_DIR}/test/local_names_test.py go $<TARGET_FILE:nast2go>
                     ${NAST_DIR}/testdata/local_names.bgn)
    add_test(NAME nast2go_decided_values
             COMMAND Python3::Interpreter ${NAST_DIR}/test/decided_values_test.py go $<TARGET_FILE:nast2go>
                     ${NAST_DIR}/testdata/decided_values.bgn)
    add_test(NAME nast2go_unions
             COMMAND Python3::Interpreter ${NAST_DIR}/test/union_test.py go $<TARGET_FILE:nast2go>
                     ${NAST_DIR}/testdata/unions.bgn)
    add_test(NAME nast2go_endian_values
             COMMAND Python3::Interpreter ${NAST_DIR}/test/endian_values_test.py go $<TARGET_FILE:nast2go>
                     ${NAST_DIR}/testdata/endian_values.bgn)
    add_test(NAME nast2go_values
             COMMAND Python3::Interpreter ${NAST_DIR}/test/values_test.py go $<TARGET_FILE:nast2go>
                     ${NAST_DIR}/testdata/values)
    add_test(NAME nast2go_align_padding
             COMMAND Python3::Interpreter ${NAST_DIR}/test/align_padding_test.py go $<TARGET_FILE:nast2go>
                     ${NAST_DIR}/testdata/values/align_padding.bgn)
    add_test(NAME nast2go_trailing_border
             COMMAND Python3::Interpreter ${NAST_DIR}/test/trailing_border_test.py go $<TARGET_FILE:nast2go>
                     ${NAST_DIR}/testdata/values/trailing_repeat.bgn)
    add_test(NAME nast2go_no_range_check
             COMMAND Python3::Interpreter ${NAST_DIR}/test/no_range_check_test.py go $<TARGET_FILE:nast2go>)
    add_test(NAME nast2go_mark_in_data
             COMMAND Python3::Interpreter ${NAST_DIR}/test/mark_in_data_test.py go $<TARGET_FILE:nast2go>)
    add_test(NAME nast2go_comments
             COMMAND Python3::Interpreter ${NAST_DIR}/test/comments_test.py $<TARGET_FILE:nast2go> ${REPO_ROOT})
    add_test(NAME nast2go_width
             COMMAND Python3::Interpreter ${NAST_DIR}/test/width_test.py go $<TARGET_FILE:nast2go>
                     ${NAST_DIR}/testdata/width.bgn)
    add_test(NAME nast2go_compute_width
             COMMAND Python3::Interpreter ${NAST_DIR}/test/compute_width_test.py go $<TARGET_FILE:nast2go>
                     ${NAST_DIR}/testdata/compute_width.bgn)
    add_test(NAME nast2go_from_bytes
             COMMAND Python3::Interpreter ${NAST_DIR}/test/from_bytes_test.py go $<TARGET_FILE:nast2go>
                     ${NAST_DIR}/testdata/from_bytes.bgn)
    add_test(NAME nast2go_ranges
             COMMAND Python3::Interpreter ${NAST_DIR}/test/range_test.py go $<TARGET_FILE:nast2go>
                     ${NAST_DIR}/testdata/ranges.bgn)
    add_test(NAME nast2go_nested_fields
             COMMAND Python3::Interpreter ${NAST_DIR}/test/nested_field_test.py $<TARGET_FILE:nast2go>
                     ${REPO_ROOT}/rebrgen/src/test/nested_match_field.bgn ${REPO_ROOT}/rebrgen/src/test/match_range_union.bgn)
    add_test(NAME nast2go_in_language_test
             COMMAND Python3::Interpreter ${NAST_DIR}/test/in_language_test.py $<TARGET_FILE:nast2go>
                     ${NAST_DIR}/testdata/tests)
else()
    message(${NAST_MISSING_RUNTIME} "nast: go not found; the nast2go value tests are not registered")
endif()
if(NAST_NODE)
    add_test(NAME nast2ts_bit_values
             COMMAND Python3::Interpreter ${NAST_DIR}/test/bit_values_test.py ts $<TARGET_FILE:nast2ts>
                     ${NAST_DIR}/testdata/bit_values.bgn)
    add_test(NAME nast2ts_array_length
             COMMAND Python3::Interpreter ${NAST_DIR}/test/array_length_test.py $<TARGET_FILE:nast2ts>
                     ${NAST_DIR}/testdata/array_length.bgn)
    add_test(NAME nast2ts_local_names
             COMMAND Python3::Interpreter ${NAST_DIR}/test/local_names_test.py ts $<TARGET_FILE:nast2ts>
                     ${NAST_DIR}/testdata/local_names.bgn)
    add_test(NAME nast2ts_decided_values
             COMMAND Python3::Interpreter ${NAST_DIR}/test/decided_values_test.py ts $<TARGET_FILE:nast2ts>
                     ${NAST_DIR}/testdata/decided_values.bgn)
    add_test(NAME nast2ts_unions
             COMMAND Python3::Interpreter ${NAST_DIR}/test/union_test.py ts $<TARGET_FILE:nast2ts>
                     ${NAST_DIR}/testdata/unions.bgn)
    add_test(NAME nast2ts_endian_values
             COMMAND Python3::Interpreter ${NAST_DIR}/test/endian_values_test.py ts $<TARGET_FILE:nast2ts>
                     ${NAST_DIR}/testdata/endian_values.bgn)
    add_test(NAME nast2ts_values
             COMMAND Python3::Interpreter ${NAST_DIR}/test/values_test.py ts $<TARGET_FILE:nast2ts>
                     ${NAST_DIR}/testdata/values)
    add_test(NAME nast2ts_align_padding
             COMMAND Python3::Interpreter ${NAST_DIR}/test/align_padding_test.py ts $<TARGET_FILE:nast2ts>
                     ${NAST_DIR}/testdata/values/align_padding.bgn)
    add_test(NAME nast2ts_trailing_border
             COMMAND Python3::Interpreter ${NAST_DIR}/test/trailing_border_test.py ts $<TARGET_FILE:nast2ts>
                     ${NAST_DIR}/testdata/values/trailing_repeat.bgn)
    add_test(NAME nast2ts_no_range_check
             COMMAND Python3::Interpreter ${NAST_DIR}/test/no_range_check_test.py ts $<TARGET_FILE:nast2ts>)
    add_test(NAME nast2ts_mark_in_data
             COMMAND Python3::Interpreter ${NAST_DIR}/test/mark_in_data_test.py ts $<TARGET_FILE:nast2ts>)
    add_test(NAME nast2ts_comments
             COMMAND Python3::Interpreter ${NAST_DIR}/test/comments_test.py $<TARGET_FILE:nast2ts> ${REPO_ROOT})
    add_test(NAME nast2ts_width
             COMMAND Python3::Interpreter ${NAST_DIR}/test/width_test.py ts $<TARGET_FILE:nast2ts>
                     ${NAST_DIR}/testdata/width.bgn)
    add_test(NAME nast2ts_compute_width
             COMMAND Python3::Interpreter ${NAST_DIR}/test/compute_width_test.py ts $<TARGET_FILE:nast2ts>
                     ${NAST_DIR}/testdata/compute_width.bgn)
    add_test(NAME nast2ts_from_bytes
             COMMAND Python3::Interpreter ${NAST_DIR}/test/from_bytes_test.py ts $<TARGET_FILE:nast2ts>
                     ${NAST_DIR}/testdata/from_bytes.bgn)
    add_test(NAME nast2ts_ranges
             COMMAND Python3::Interpreter ${NAST_DIR}/test/range_test.py ts $<TARGET_FILE:nast2ts>
                     ${NAST_DIR}/testdata/ranges.bgn)
else()
    message(${NAST_MISSING_RUNTIME} "nast: node not found; the nast2ts value tests are not registered")
endif()

# Windows では futils が dll なので、実行できるように隣へ置く。
# Windows では futils が dll なので、実行できるように隣へ置く。
#
# どのツールを建てても要るものなので、nast_core に紐づける。以前は
# nast_test の POST_BUILD にしていたが、それだと `-t nast_backend` だけを
# 建てたツリーに dll が来ず、起動が 0xC0000135 (DLL not found) で落ちた。
if(WIN32)
    get_filename_component(_futils_lib_dir "${FUTILS_LIB}" DIRECTORY)
    add_custom_target(nast_runtime_dll ALL
        COMMAND ${CMAKE_COMMAND} -E make_directory "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${_futils_lib_dir}/libfutils.dll"
                "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/libfutils.dll"
        COMMENT "copying libfutils.dll next to the tools"
        VERBATIM)
    # どのツールも起動に要るので、実行ファイル全部から依存させる。
    foreach(t nast2wirespec nast2kaitai nast2go nast2ts nast2ir nast_test nast_corpus nast_dump nast_unparse_test nast_wire_test nast_backend
              nast_coverage nast_fn_fallible nast_lex_split nast_parse_split nast_token_cost)
        if(TARGET ${t})
            add_dependencies(${t} nast_runtime_dll)
        endif()
    endforeach()
endif()
