# nast2go が整数の要る所に来た format の値を理由つきで断ることと、配列の長さだけは
# 通すこと (testdata/format_value.bgn)。黙ってコンパイルできない Go を出さないための確認。
# 使い方: cmake -DNAST2GO=<nast2go> -DINPUT=<format_value.bgn> -P refuse_test.cmake
execute_process(COMMAND "${NAST2GO}" -i "${INPUT}"
                RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
if(NOT rc EQUAL 0)
    message(FATAL_ERROR "nast2go failed (${rc}): ${err}")
endif()
set(expected
    "skipped ExplicitCast: [0-9]+:[0-9]+: conversion of a value of format Leb to uint64"
    "skipped Arg: [0-9]+:[0-9]+: argument 1 of take is a value of format Leb"
    "skipped Ret: .*return of a value of format Leb from a fn that returns uint64"
    "skipped Asg: .*assignment of a value of format Leb to a variable of another type"
    "skipped Idx: [0-9]+:[0-9]+: index by a value of format Leb")
set(bad 0)
foreach(e IN LISTS expected)
    if(NOT err MATCHES "${e}")
        message(SEND_ERROR "missing: ${e}")
        set(bad 1)
    endif()
endforeach()
if(NOT out MATCHES "type Len struct")
    message(SEND_ERROR "Len (array length read through the cast method) was not generated")
    set(bad 1)
endif()
if(err MATCHES "skipped Len")
    message(SEND_ERROR "Len was skipped")
    set(bad 1)
endif()
if(bad)
    message(FATAL_ERROR "stderr:\n${err}")
endif()
