#!/usr/bin/env python3
# Test logic for ebm2c
import sys
import os
import re
import shutil
import subprocess
import pathlib
import json

import unictest_compile
import unictest_report
import unictest_accessor


def main():
    TEST_TARGET_FILE = sys.argv[1]  # The generated .c file
    INPUT_FILE = sys.argv[2]
    OUTPUT_FILE = sys.argv[3]
    TEST_TARGET_FORMAT = sys.argv[4]  # The struct name

    print(f"Testing {TEST_TARGET_FILE} with {INPUT_FILE} and {OUTPUT_FILE}")

    # The program of a format is built once for all of its inputs (unictest_compile): the
    # project is next to the generated code, which the inputs of the format share.
    generated_c_file = pathlib.Path(TEST_TARGET_FILE).resolve()
    format_name = re.sub(r"\W+", "_", TEST_TARGET_FORMAT)
    proj_dir = generated_c_file.parent / f"{generated_c_file.stem}_{format_name}_c_proj"

    # The generated code is copied to generated.h, a single-header library
    generated_h_name = "generated.h"

    # The accessor check (script/unictest_accessor.py): the same program run again with
    # --accessor copies the decoded object through its getters and setters into a new one,
    # and prints the result. Its code is accessor.inc, which main.c includes if it is there.
    accessor_structs = unictest_accessor.load(generated_c_file.parent / "test_info.json")
    accessor_entry = unictest_accessor.find_struct(accessor_structs, TEST_TARGET_FORMAT) if accessor_structs else None
    accessor_skip = None
    if os.environ.get("UNICTEST_ACCESSOR", "1") == "0":
        accessor_skip = "turned off (UNICTEST_ACCESSOR=0)"
    elif accessor_structs is None:
        accessor_skip = "no accessor list in the test info"
    elif accessor_entry is None:
        accessor_skip = f"no accessor list of {TEST_TARGET_FORMAT}"
    accessor_inc = proj_dir / "accessor.inc"

    # The test harness
    main_c = f"""
    #include <stdio.h>
    #include <stdlib.h> 
    #include <string.h>
    #include <stdbool.h>

    /* EBM_C_FAIL_SWEEP=1: before the test, decode and encode again and again, each time with the
       n-th allocation (append, allocate, reserve, grow) failing, n = 1, 2, ...: LeakSanitizer then finds
       what a failed decode or encode does not free */
    static long ebm_fail_at = 0;
    static long ebm_alloc_calls = 0;
    static int ebm_alloc_fails(void) {{
        return ebm_fail_at && ++ebm_alloc_calls == ebm_fail_at;
    }}

    #define EBM_FUNCTION_PROLOGUE() do {{\\
      if (!ebm_fail_at) printf("Function prologue %s %llx\\n",__func__,(unsigned long long)input->offset);\\
    }} while(0)

    #define EBM_FUNCTION_EPILOGUE() do {{\\
        if (!ebm_fail_at) printf("Function epilogue %s %llx\\n",__func__,(unsigned long long)input->offset);\\
    }} while(0)

    #include "{generated_h_name}"

    

    /* 
       Assumptions based on ebm2c generation:

       1. Struct name is {TEST_TARGET_FORMAT}

       2. Decode function: int {TEST_TARGET_FORMAT}_decode({TEST_TARGET_FORMAT}* self, DecoderInput* input);

       3. Encode function: int {TEST_TARGET_FORMAT}_encode({TEST_TARGET_FORMAT}* self, EncoderInput* input);

       4. DecoderInput and EncoderInput structs are defined in generated code.
    */

    void default_set_last_error(const char* msg) {{
        fprintf(stderr, "EBM Error: %s\\n", msg);
    }}

    #ifdef LAST_ERROR_HANDLER
    void* default_allocate(struct DecoderInput* self, size_t size) {{
        (void)self;
        if (ebm_alloc_fails()) return NULL;
        return malloc(size);
    }}

    #ifdef EBM_DEALLOCATE
    /* releases what default_allocate returned (a recursive struct field) */
    void default_deallocate(FreeFunctionInput* self, void* ptr) {{
        (void)self;
        free(ptr);
    }}
    #endif

    /* Assumes vector structure matches VECTOR_OF(void) */
    #ifdef VECTOR_OF
    typedef struct {{
        void* data;
        size_t size;
        size_t capacity;
    }} GenericVector;

    /* a vector with capacity 0 and data is a view (of the input, or of an array): the generated code
       must not grow it, as realloc would get a pointer that no one allocated */
    static void ebm_not_a_view(const GenericVector* vector, const char* what) {{
        if (vector->capacity == 0 && vector->data) {{
            fprintf(stderr, "%s got a view (capacity 0, data %p)\\n", what, vector->data);
            abort();
        }}
    }}

    int default_append(struct DecoderInput* self, VECTOR_OF(void)* vector_void, const void* elem_data, size_t elem_size,const char* type_str) {{
        (void)self;
        (void)type_str;
        GenericVector* vector = (GenericVector*)vector_void;
        ebm_not_a_view(vector, "append");
        if (vector->size >= vector->capacity) {{
            if (ebm_alloc_fails()) return -1;
            size_t new_capacity = vector->capacity == 0 ? 4 : vector->capacity * 2;
            void* new_data = realloc(vector->data, new_capacity * elem_size);
            if (!new_data) return -1;
            vector->data = new_data;
            vector->capacity = new_capacity;
        }}
        memcpy((char*)vector->data + (vector->size * elem_size), elem_data, elem_size);
        vector->size++;
        return 0;
    }}

    /* EBM_C_DECODER_RESERVE=1: DecoderInput.reserve is given (without it, append grows each vector).
       A reserve that fails grows the vector half of the way first, as a handler that grows in steps may */
    int default_decoder_reserve(struct DecoderInput* self, VECTOR_OF(void)* vector_void, size_t size, size_t elem_size) {{
        (void)self;
        GenericVector* vector = (GenericVector*)vector_void;
        ebm_not_a_view(vector, "DecoderInput.reserve");
        if (vector->capacity >= size) return 0;
        size_t target = size;
        int fails = ebm_alloc_fails();
        if (fails) {{
            target = vector->capacity + (size - vector->capacity) / 2;
            if (target <= vector->capacity) return -1;
        }}
        if (elem_size && target > (size_t)-1 / elem_size) return -1;
        void* data = realloc(vector->data, target * elem_size);
        if (!data) return -1;
        vector->data = data;
        vector->capacity = target;
        return fails ? -1 : 0;
    }}

    static const uint8_t* input_begin = NULL;
    static const uint8_t* input_end = NULL;

    void default_free(FreeFunctionInput* self, VECTOR_OF(void)* vector_void, size_t elem_size) {{
        (void)self;
        GenericVector* vector = (GenericVector*)vector_void;
        (void)elem_size;
        /* capacity 0: allocated by no one (a view of the input, or empty). Only this rule: a view
           with capacity is freed here and found by ASan, an allocation without it is found by LSan */
        if (vector->capacity == 0) {{
            return;
        }}
        /* the vector is left as it is: a free callback of a user need not clear it, so a
           vector that the generated code frees twice has to be a double free here too */
        if (vector->data) {{
            free(vector->data);
        }}
    }}
    #endif
    #endif

    /* EBM_C_GROW=1 (built with EBM_C_ENCODER_GROW): the output starts empty, and grow gives it only
       the room it asks for, always at another address, so that a pointer into the buffer from before
       a grow is found by ASan */
    static int encoder_grow(EncoderInput* self, size_t size) {{
        if (ebm_alloc_fails()) return -1;
        size_t capacity = self->offset + size;
        uint8_t* data = (uint8_t*)malloc(capacity ? capacity : 1);
        if (!data) return -1;
        if (self->data_end != self->data) memcpy(data, self->data, (size_t)(self->data_end - self->data)); /* all of it: bits may be written after offset */
        free(self->data);
        self->data = data;
        self->data_end = data + capacity;
        return 0;
    }}
    #ifdef EBM_SCRATCH_ENCODER
    static int encoder_reserve(EncoderInput* self, VECTOR_OF(void)* vector_void, size_t size, size_t elem_size) {{
        (void)self;
        GenericVector* vector = (GenericVector*)vector_void;
        if (vector->capacity >= size) return 0;
        if (ebm_alloc_fails()) return -1;
        void* data = malloc(size * elem_size);
        if (!data) return -1;
        if (vector->size) memcpy(data, vector->data, vector->size * elem_size);
        vector->data = data;
        vector->capacity = size;
        return 0;
    }}
    #endif

    #if __has_include("accessor.inc")
    #include "accessor.inc"
    #endif

    int main(int argc, char *argv[]) {{

        if (argc < 3) {{

            fprintf(stderr, "Usage: %s <input_file> <output_file>\\n", argv[0]);

            return 1;

        }}

    

        const char* input_path = argv[1];

        const char* output_path = argv[2];

    

        /* Read input file */

        FILE* fp_in = fopen(input_path, "rb");

        if (!fp_in) {{

            fprintf(stderr, "Failed to open input file '%s'\\n", input_path);

            return 1;

        }}

    

        fseek(fp_in, 0, SEEK_END);

        long input_len = ftell(fp_in);

        fseek(fp_in, 0, SEEK_SET);

    

        uint8_t* input_buffer = (uint8_t*)malloc(input_len);

        if (!input_buffer) {{

            fprintf(stderr, "Failed to allocate memory for input buffer\\n");

            fclose(fp_in);

            return 1;

        }}

        if (fread(input_buffer, 1, input_len, fp_in) != (size_t)input_len) {{

            fprintf(stderr, "Failed to read input file\\n");

            free(input_buffer);

            fclose(fp_in);

            return 1;

        }}

        fclose(fp_in);

        #ifdef VECTOR_OF
        input_begin = input_buffer;
        input_end = input_buffer + input_len;
        #endif

        /* Setup Decoder */

        DecoderInput decoder_input;

        memset(&decoder_input, 0, sizeof(decoder_input));

        decoder_input.data = input_buffer;

        decoder_input.data_end = input_buffer + input_len;

        decoder_input.offset = 0;
        #ifdef LAST_ERROR_HANDLER
        decoder_input.set_last_error = default_set_last_error;
        #endif
        #ifdef EBM_ALLOCATE
        decoder_input.allocate = default_allocate;
        #endif
        #ifdef VECTOR_OF
        decoder_input.append = default_append;
        #ifdef RESERVE_HANDLER
        if (getenv("EBM_C_DECODER_RESERVE")) {{
            decoder_input.reserve = default_decoder_reserve;
        }}
        #endif
        #endif
        /* decoder_input.can_read = NULL; */ /* Use default logic */

        #ifdef HAVE_ACCESSOR_CHECK
        if (argc > 3 && strcmp(argv[3], "--accessor") == 0) {{
            int accessor_res = accessor_main(input_buffer, (size_t)input_len, &decoder_input, argc, argv);
            free(input_buffer);
            return accessor_res;
        }}
        #endif

        

        /* Decode */

        {TEST_TARGET_FORMAT} target_obj;

        memset(&target_obj, 0, sizeof(target_obj)); // Initialize struct

        

        /* 

           Note: We assume the standard naming pattern <Struct>_decode 

           and that it takes self pointer first.

        */

        #if defined(VECTOR_OF) || defined(EBM_DEALLOCATE)
        FreeFunctionInput free_input;
        memset(&free_input, 0, sizeof(free_input));
        #endif
        #ifdef VECTOR_OF
        free_input.free = default_free;
        #endif
        #ifdef EBM_DEALLOCATE
        free_input.deallocate = default_deallocate;
        #endif
        #ifdef EBM_DECODER_FREE_INPUT
        /* frees a struct decoded into a temporary when its decode fails */
        decoder_input.free_input = &free_input;
        #endif

        if (getenv("EBM_C_FAIL_SWEEP")) {{
            /* n = 1..200, then larger steps: the number of the allocation that fails */
            for (long n = 1; n < 1000000; n = n < 200 ? n + 1 : n + n / 8) {{
                ebm_fail_at = n;
                ebm_alloc_calls = 0;
                DecoderInput in = decoder_input;
                {TEST_TARGET_FORMAT} obj;
                memset(&obj, 0, sizeof(obj));
                if ({TEST_TARGET_FORMAT}_decode(&obj, &in) == 0) {{
                    size_t capacity = input_len * 2 < 1024 ? 1024 : input_len * 2;
                    EncoderInput out;
                    memset(&out, 0, sizeof(out));
                    if (getenv("EBM_C_GROW")) {{
                        out.grow = encoder_grow;
                    }}
                    else {{
                        out.data = (uint8_t*)malloc(capacity);
                        out.data_end = out.data + capacity;
                    }}
                    #ifdef EBM_SCRATCH_ENCODER
                    out.reserve = encoder_reserve;
                    out.free_input = &free_input;
                    #endif
                    {TEST_TARGET_FORMAT}_encode(&obj, &out);
                    free(out.data);
                }}
                #if defined(VECTOR_OF) || defined(EBM_DEALLOCATE)
                {TEST_TARGET_FORMAT}_free(&obj, &free_input);
                #endif
                if (ebm_alloc_calls < n) break; /* no allocation failed: every one was tried */
            }}
            ebm_fail_at = 0;
            ebm_alloc_calls = 0;
        }}

        int decode_res = {TEST_TARGET_FORMAT}_decode(&target_obj, &decoder_input);

        

        if (decode_res != 0) {{

            fprintf(stderr, "Decode failed with code %d\\n", decode_res);

            #if defined(VECTOR_OF) || defined(EBM_DEALLOCATE)
            /* the fields decoded before the error stay allocated */
            {TEST_TARGET_FORMAT}_free(&target_obj, &free_input);
            #endif

            free(input_buffer);

            return 10;

        }}

    

        /* Setup Encoder */

        size_t output_capacity = input_len * 2; /* Start with double input size */

        if (output_capacity < 1024) output_capacity = 1024;

        

        uint8_t* output_buffer = (uint8_t*)malloc(output_capacity);

        if (!output_buffer) {{

             fprintf(stderr, "Failed to allocate memory for output buffer\\n");

             free(input_buffer);

             return 1;

        }}

    

        EncoderInput encoder_input;

        memset(&encoder_input, 0, sizeof(encoder_input));

        encoder_input.data = output_buffer;

        encoder_input.data_end = output_buffer + output_capacity;
        if (getenv("EBM_C_GROW")) {{
            free(output_buffer);
            output_buffer = NULL;
            encoder_input.data = NULL;
            encoder_input.data_end = NULL;
            encoder_input.grow = encoder_grow;
        }}
        #ifdef EBM_SCRATCH_ENCODER
        encoder_input.reserve = encoder_reserve;
        encoder_input.free_input = &free_input;
        #endif

        encoder_input.offset = 0;

        #ifdef VECTOR_OF
        /* encoder_input.emit = NULL; */ /* Use fixed buffer for now, simplest for test */
        #endif
        #ifdef LAST_ERROR_HANDLER
        encoder_input.set_last_error = default_set_last_error;
        #endif

    

        /* Encode */

        int encode_res = {TEST_TARGET_FORMAT}_encode(&target_obj, &encoder_input);

        

        if (encode_res != 0) {{

            fprintf(stderr, "Encode failed with code %d\\n", encode_res);

            #if defined(VECTOR_OF) || defined(EBM_DEALLOCATE)
            {TEST_TARGET_FORMAT}_free(&target_obj, &free_input);
            #endif

            free(input_buffer);

            free(encoder_input.data);

            return 20;

        }}

    

        /* Write output file */

        FILE* fp_out = fopen(output_path, "wb");

        if (!fp_out) {{

            fprintf(stderr, "Failed to open output file '%s'\\n", output_path);

            free(input_buffer);

            free(encoder_input.data);

            return 1;

        }}

        fwrite(encoder_input.data, 1, encoder_input.offset, fp_out);

        fclose(fp_out);

    

        #if defined(VECTOR_OF) || defined(EBM_DEALLOCATE)
        {TEST_TARGET_FORMAT}_free(&target_obj, &free_input); /* before the input buffer: a vector of bytes points into it */
        #endif

        free(input_buffer);

        free(encoder_input.data);

        return 0;
    }}
    """

    executable_name = "test_runner.exe" if os.name == "nt" else "test_runner"
    executable_path = proj_dir / executable_name
    compile_error = proj_dir / "accessor_compile_error.txt"
    # The flags that the CMake project of Debug had
    build_command = [shutil.which("clang") or "clang", f"-I{proj_dir}"]
    if os.name != "nt":
        build_command += ["-fsanitize=address"]
    build_command += ["-g"]
    if os.environ.get("EBM_C_GROW"):
        build_command += ["-DEBM_C_ENCODER_GROW"]
    if os.name != "nt":
        # -Werror: the generated code and this harness have no warning. -Wno-tautological-compare: a
        # comparison that the .bgn writes (`n == n` of src/test/failing_function.bgn) is the author's
        build_command += ["-Wall", "-Wextra", "-Werror", "-Wno-tautological-compare"]
    build_command += [(proj_dir / "main.c").as_posix(), "-o", executable_path.as_posix()]

    def compile_project(proj_dir: pathlib.Path) -> subprocess.CompletedProcess:
        shutil.copyfile(generated_c_file, proj_dir / generated_h_name)
        (proj_dir / "main.c").write_text(main_c, encoding="utf-8")
        if accessor_skip is None:
            accessor_inc.write_text(unictest_accessor.c_code(accessor_structs, accessor_entry), encoding="utf-8")
        print(f"Building: {' '.join(build_command)}", flush=True)
        # Capture (rather than pass through) so we can surface the clang diagnostic
        # as the failure reason; the full log is still re-emitted for the artifact.
        result = subprocess.run(build_command, cwd=proj_dir, capture_output=True, text=True)
        if result.returncode != 0 and accessor_inc.exists():
            # the generated code may compile without the accessor check: build it again without it
            accessor_error = (result.stdout or "") + (result.stderr or "")
            accessor_inc.unlink()
            result = subprocess.run(build_command, cwd=proj_dir, capture_output=True, text=True)
            if result.returncode == 0:
                compile_error.write_text(accessor_error, encoding="utf-8")
        return result

    print("\nBuilding the C test program...")
    result = unictest_compile.compile_once(proj_dir, compile_project)
    sys.stdout.write(result.stdout or "")
    sys.stderr.write(result.stderr or "")
    if result.returncode != 0:
        print("C compilation failed!")
        print("UNICTEST_ACCESSOR: skipped: the generated code does not compile | copied=0 absent=0 skipped=-", flush=True)
        unictest_report.fail("compile", (result.stdout or "") + (result.stderr or ""))

    print("Compilation successful.")

    # Run the compiled test executable

    print("for VSCode debugging")
    print(
        json.dumps(
            {
                "type": "cppvsdbg" if os.name == "nt" else "cppdbg",
                "request": "launch",
                "cwd": os.getcwd(),
                "name": f"Debug ebm2c unictest ({TEST_TARGET_FORMAT})",
                "program": executable_path.as_posix(),
                "args": [
                    INPUT_FILE,
                    OUTPUT_FILE,
                ],
                "stopAtEntry": True,
            },
            indent=4,
        )
    )

    print(f"\nRunning compiled test: {executable_path.as_posix()}")
    proc = subprocess.run(
        [
            executable_path.as_posix(),
            INPUT_FILE,
            OUTPUT_FILE,
        ],
        capture_output=True,
        text=True,
    )
    sys.stdout.write(proc.stdout or "")
    sys.stderr.write(proc.stderr or "")

    unictest_accessor.run_check(proc.returncode, accessor_skip, compile_error,
                                [executable_path.as_posix(), INPUT_FILE, OUTPUT_FILE], OUTPUT_FILE, r".*\berror:")

    if proc.returncode != 0:
        print(f"Test executable failed with exit code {proc.returncode}")
        # The harness (main.c) prints "Decode failed with code X" / "Encode
        # failed with code X" and exits 10 / 20; map that to the phase.
        phase = {10: "decode", 20: "encode"}.get(proc.returncode, "run")
        unictest_report.fail(phase, proc.stderr, code=proc.returncode)

    sys.exit(proc.returncode)


if __name__ == "__main__":
    main()
