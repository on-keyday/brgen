/*license*/
#pragma once
#include <deque>

#include <cstddef>
#include <unordered_map>
#include <vector>
#include "ebm/extended_binary_module.hpp"
#include "helper/defer.h"
namespace ebm2rmw {
    // In the scratch of READ_BYTES, with the TypeKind of the target: input_pos stays.
    // flags in the scratch of READ_BYTE and READ_BYTES
    constexpr std::uint64_t read_bytes_peek = std::uint64_t(1) << 32;
    // the offset in the target is on the top of the stack, not in the instruction
    constexpr std::uint64_t read_offset_on_stack = std::uint64_t(1) << 33;

    // The interpreter holds every integer in 64 bits. A NOP with this flag makes the top
    // of the stack a value of an integer type: the lower bits of the scratch are its
    // width, and int_type_signed extends the sign of it.
    constexpr std::uint64_t int_type_flag = std::uint64_t(1) << 32;
    constexpr std::uint64_t int_type_signed = std::uint64_t(1) << 33;

    constexpr std::uint64_t to_int_type(std::uint64_t value, std::uint64_t int_type) {
        auto bits = int_type & 0xffffffff;
        if (bits == 0 || bits >= 64) {
            return value;
        }
        auto mask = (std::uint64_t(1) << bits) - 1;
        value &= mask;
        if ((int_type & int_type_signed) && (value >> (bits - 1))) {
            value |= ~mask;
        }
        return value;
    }

    static_assert(to_int_type(0x0f, int_type_flag | int_type_signed | 4) == ~std::uint64_t(0));
    static_assert(to_int_type(0x17, int_type_flag | int_type_signed | 4) == 7);
    static_assert(to_int_type(0x1ff, int_type_flag | 8) == 0xff);

    // A NOP with one of these flags:
    // makes a vector with the elements of the array on the top of the stack
    constexpr std::uint64_t array_to_vector_flag = std::uint64_t(1) << 34;
    // pushes Env::byte_strings[lower 32 bits]
    constexpr std::uint64_t push_byte_string_flag = std::uint64_t(1) << 35;
    // converts a floating point number; the first width is the one of the source
    constexpr std::uint64_t float_conversion_flag = std::uint64_t(1) << 36;
    constexpr std::uint64_t float_conversion_from_int = std::uint64_t(1) << 37;
    constexpr std::uint64_t float_conversion_to_int = std::uint64_t(1) << 38;
    constexpr std::uint64_t float_conversion_signed = std::uint64_t(1) << 39;  // the integer is signed

    // In the scratch of PUSH_SEEK_SUB_INPUT: up to the end of the whole input. No length is on the stack.
    constexpr std::uint64_t seek_to_end = 1;

    // In the scratch of PUSH_SUB_INPUT and POP_SUB_OUTPUT: `x :T(input = data)` (ADR 0070). The lower 32
    // bits are the TypeKind of data (VECTOR or ARRAY). PUSH_SUB_INPUT pops data and reads from its bytes,
    // POP_SUB_INPUT goes back to the input where it was. PUSH_SUB_OUTPUT pops nothing and writes after
    // the output; POP_SUB_OUTPUT pops a variable, takes what was written into it and out of the output.
    constexpr std::uint64_t from_bytes_flag = std::uint64_t(1) << 41;

    // In the scratch of a NOP and of VECTOR_PUSH: the place on the top of the stack, or the new
    // element, is the one of a format that contains itself. The lower 32 bits are the size of its object.
    constexpr std::uint64_t recursive_object_flag = std::uint64_t(1) << 40;

    // In the scratch of a NOP: makes a copy of the value on the top of the stack, with all that it refers to
    constexpr std::uint64_t copy_value_flag = std::uint64_t(1) << 42;
    // the parameter at the lower 32 bits becomes a copy of the argument
    constexpr std::uint64_t copy_parameter_flag = std::uint64_t(1) << 43;

    // In the scratch of a NOP: the place of a union is on the top of the stack. hold_case_flag takes it, and the
    // union holds the case of the lower 32 bits from now on: it is cleared, if it held another one.
    // holds_case_flag makes it whether the union holds that case.
    constexpr std::uint64_t hold_case_flag = std::uint64_t(1) << 44;
    constexpr std::uint64_t holds_case_flag = std::uint64_t(1) << 45;

    // the widths in bits of the operands and of the result
    constexpr std::uint64_t operand_widths(std::uint64_t first, std::uint64_t second, std::uint64_t result = 0) {
        return first << 8 | second << 16 | result << 24;
    }

    constexpr std::uint64_t first_width(std::uint64_t scratch) {
        return scratch >> 8 & 0xff;
    }

    constexpr std::uint64_t second_width(std::uint64_t scratch) {
        return scratch >> 16 & 0xff;
    }

    constexpr std::uint64_t result_width(std::uint64_t scratch) {
        return scratch >> 24 & 0xff;
    }

    // in the scratch of a binary operation
    constexpr std::uint64_t signed_operands = 1;     // a comparison, a division or a right shift of signed integers
    constexpr std::uint64_t elements_operands = 2;   // a comparison of the contents of arrays, vectors and strings
    constexpr std::uint64_t floating_operands = 4;   // an operation on floating point numbers; with operand_widths, also in the scratch of a unary operation

    struct Instruction {
        ebm::Instruction instr;
        std::string str_repr;
        std::uint64_t scratch = 0;
        ebm::TypeRef type_info;
    };

    struct FunctionDecl {
        std::vector<Instruction> instructions;
        size_t local_count = 0;
        std::unordered_map<ebm::StatementRef, size_t> local_indices;
        size_t param_count = 0;
        std::unordered_map<ebm::StatementRef, size_t> param_indices;
        size_t structs_area = 0;
    };

    struct Env {
        // of string literals; a deque, because objects point at them
        std::deque<std::vector<std::uint8_t>> byte_strings;

       private:
        FunctionDecl* instructions;

        std::map<ebm::StatementRef, FunctionDecl> functions;
        std::vector<ebm::StatementRef> function_insert_order;

       public:
        const FunctionDecl* get_current_function() const {
            return instructions;
        }
        const std::vector<Instruction>& get_instructions() const {
            return instructions->instructions;
        }

        std::vector<Instruction>& access_instructions() {
            return instructions->instructions;
        }

        void add_local(ebm::StatementRef local_id) {
            auto& func = *instructions;
            if (func.local_indices.find(local_id) == func.local_indices.end()) {
                func.local_indices[local_id] = func.local_count++;
            }
        }

        size_t struct_area_offset(size_t size) {
            auto& func = *instructions;
            size_t offset = func.structs_area;
            func.structs_area += size;
            return offset;
        }

        bool has_local(ebm::StatementRef local_id) const {
            return instructions->local_indices.contains(local_id);
        }

        size_t get_local(ebm::StatementRef local_id) const {
            auto& func = *instructions;
            auto found = func.local_indices.find(local_id);
            assert(found != func.local_indices.end());
            return found->second;
        }

        void add_param(ebm::StatementRef param_id) {
            auto& func = *instructions;
            if (func.param_indices.find(param_id) == func.param_indices.end()) {
                func.param_indices[param_id] = func.param_count++;
            }
        }

        size_t get_param(ebm::StatementRef param_id) const {
            auto& func = *instructions;
            auto found = func.param_indices.find(param_id);
            assert(found != func.param_indices.end());
            return found->second;
        }

        void add_instruction(const ebm::Instruction& instr, std::string str_repr, std::uint64_t scratch = 0, ebm::TypeRef type_info = {}) {
            instructions->instructions.push_back(Instruction{
                .instr = instr,
                .str_repr = std::move(str_repr),
                .scratch = scratch,
                .type_info = type_info,
            });
        }

        bool has_function(ebm::StatementRef func_id) const {
            return functions.find(func_id) != functions.end();
        }

        auto new_function(ebm::StatementRef func_id) {
            auto old = instructions;
            if (!has_function(func_id)) {
                functions[func_id] = {};
                function_insert_order.push_back(func_id);
            }
            instructions = &functions[func_id];
            return futils::helper::defer([&, old] {
                instructions = old;
            });
        }

        std::map<ebm::StatementRef, FunctionDecl>& get_functions() {
            return functions;
        }

        std::vector<ebm::StatementRef>& get_function_insert_order() {
            return function_insert_order;
        }
    };
}  // namespace ebm2rmw
