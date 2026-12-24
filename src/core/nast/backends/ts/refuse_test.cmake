# nast2ts が整数の要る所に来た format の値を nast2go と同じ文で断ることと、配列の長さだけは
# cast method の呼び出し (`Leb_u64(v.len)`) にして通すこと (testdata/format_value.bgn)。
# 型の名前 (`to number`) だけが nast2go (`to uint64`) と違う。
# 使い方: cmake -DNAST2TS=<nast2ts> -DINPUT=<format_value.bgn> -P refuse_test.cmake
execute_process(COMMAND "${NAST2TS}" -i "${INPUT}"
                RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
if(NOT rc EQUAL 0)
    message(FATAL_ERROR "nast2ts failed (${rc}): ${err}")
endif()
set(expected
    "skipped ExplicitCast: [0-9]+:[0-9]+: conversion of a value of format Leb to number"
    "skipped Arg: [0-9]+:[0-9]+: argument 1 of take is a value of format Leb"
    "skipped Ret: .*return of a value of format Leb from a fn that returns number"
    "skipped Asg: .*assignment of a value of format Leb to a variable of another type"
    "skipped Idx: [0-9]+:[0-9]+: index by a value of format Leb")
set(bad 0)
foreach(e IN LISTS expected)
    if(NOT err MATCHES "${e}")
        message(SEND_ERROR "missing: ${e}")
        set(bad 1)
    endif()
endforeach()
if(NOT out MATCHES "export interface Len " OR NOT out MATCHES "Leb_u64\\(v\\.len\\)")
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
