/*license*/
#pragma once

#include "../codegen.hpp"
#include "binary/flags.h"
#include "ebm/extended_binary_module.hpp"
#include "helper/defer.h"

namespace std {
    template <>
    struct hash<std::pair<size_t, ebm::TypeRef>> {
        size_t operator()(const std::pair<size_t, ebm::TypeRef>& p) const {
            return std::hash<size_t>()(p.first) ^ std::hash<ebm::TypeRef>()(p.second);
        }
    };
}  // namespace std

namespace ebm2rmw {

    struct TypeLayout {
        ebm::TypeRef type;
        size_t size = 0;

        TypeLayout() = default;

        explicit TypeLayout(ebm::TypeRef type, size_t size)
            : type(type), size(size) {}
    };

    struct FieldLayout {
        ebm::StatementRef field;
        TypeLayout type;
        size_t offset = 0;

        FieldLayout(ebm::StatementRef field, TypeLayout type_layout, size_t offset)
            : field(field), type(type_layout), offset(offset) {}
    };

    struct StructLayout {
        ebm::StatementRef struct_ref;
        ebm::TypeRef type;
        std::vector<FieldLayout> fields;
        size_t size = 0;

        void add_field(ebm::StatementRef related, TypeLayout type) {
            fields.emplace_back(related, type, size);
            size += type.size;
        }
    };

    struct ArrayLayout {
        TypeLayout element_type;
        size_t length;
        size_t size;
    };

    struct VectorLayout {
        TypeLayout element_type;
    };

    // A union field has the bytes that its cases share, and after them the number of the case it holds,
    // counted from 1 (0: none yet). The fields do not always tell the case: a state can choose it.
    constexpr size_t union_case_size = 2;

    inline size_t union_case(futils::view::rvec bytes) {
        const auto at = bytes.size() - union_case_size;
        return size_t(bytes[at]) | size_t(bytes[at + 1]) << 8;
    }

    // The object holds the case (from 0); what another case had is cleared
    inline void hold_union_case(futils::view::wvec bytes, size_t index) {
        if (union_case(bytes) == index + 1) {
            return;
        }
        std::fill(bytes.begin(), bytes.end(), 0);
        const auto at = bytes.size() - union_case_size;
        bytes[at] = (index + 1) & 0xff;
        bytes[at + 1] = (index + 1) >> 8 & 0xff;
    }

    struct UnionLayout {
        std::vector<TypeLayout> variants;
        size_t size;
    };

    struct TypeLayoutContext {
       private:
        std::unordered_map<ebm::TypeRef, TypeLayout> type_layouts;
        std::unordered_map<ebm::StatementRef, StructLayout> struct_layouts;
        std::unordered_map<ebm::TypeRef, ArrayLayout> array_layouts;
        std::unordered_map<std::pair<size_t, /*element_type*/ ebm::TypeRef>, ebm::TypeRef> array_layout_reverse_lookup;
        std::unordered_map<ebm::TypeRef, VectorLayout> vector_layouts;
        std::unordered_map<ebm::TypeRef, UnionLayout> union_layouts;
        std::unordered_map<ebm::TypeRef, ebm::StatementRef> struct_union_match_stmts;  // TypeRef → lowered match StatementRef
        std::unordered_map<ebm::TypeRef, ebm::StatementRef> struct_union_selector_fns;  // TypeRef → compiled selector fn key
        std::unordered_map<ebm::TypeRef, ebm::StatementRef> vector_length_fns;          // VECTOR TypeRef → compiled length_expr fn key
        ebm::TypeRef u8_type;

        friend struct LayoutAccess;

       public:
        // The formats that contain themselves whose layout is still to be made: it may need the
        // layout of the struct that is being analyzed.
        std::vector<ebm::TypeRef> pending_recursive_structs;
        std::vector<ebm::StatementRef> structs_in_progress;

        const StructLayout* get_struct_layout(ebm::StatementRef struct_ref) const {
            auto it = struct_layouts.find(struct_ref);
            return it != struct_layouts.end() ? &it->second : nullptr;
        }

        void set_u8_type(ebm::TypeRef type) {
            u8_type = type;
        }

        void add_type_layout(ebm::TypeRef type, TypeLayout layout) {
            type_layouts[type] = layout;
        }

        void add_struct_layout(ebm::StatementRef struct_ref, StructLayout layout) {
            struct_layouts[struct_ref] = std::move(layout);
        }

        void add_array_layout(ebm::TypeRef type, ArrayLayout layout) {
            array_layouts[type] = layout;
            array_layout_reverse_lookup[std::make_pair(layout.length, layout.element_type.type)] = type;
        }

        void add_vector_layout(ebm::TypeRef type, VectorLayout layout) {
            vector_layouts[type] = layout;
        }

        void add_union_layout(ebm::TypeRef type, UnionLayout layout) {
            union_layouts[type] = std::move(layout);
        }

        void add_struct_union_match_stmt(ebm::TypeRef type, ebm::StatementRef match_stmt) {
            struct_union_match_stmts[type] = match_stmt;
        }

        void add_struct_union_selector_fn(ebm::TypeRef type, ebm::StatementRef selector_fn) {
            struct_union_selector_fns[type] = selector_fn;
        }

        TypeLayout* get_type_layout(ebm::TypeRef type) {
            auto it = type_layouts.find(type);
            if (it != type_layouts.end()) {
                return &it->second;
            }
            return nullptr;
        }

        std::unordered_map<ebm::TypeRef, ebm::StatementRef>& get_struct_union_match_stmts() {
            return struct_union_match_stmts;
        }

        ebm::StatementRef* get_struct_union_selector_fn(ebm::TypeRef type) {
            auto it = struct_union_selector_fns.find(type);
            if (it != struct_union_selector_fns.end()) return &it->second;
            return nullptr;
        }

        void add_vector_length_fn(ebm::TypeRef type, ebm::StatementRef fn) {
            vector_length_fns[type] = fn;
        }

        ebm::StatementRef* get_vector_length_fn(ebm::TypeRef type) {
            auto it = vector_length_fns.find(type);
            if (it != vector_length_fns.end()) return &it->second;
            return nullptr;
        }
    };

    constexpr size_t pointer_size = 4;  // we use 4 byte pointer in layout, which can save memory compared to 8 byte pointer, but it can be changed to 8 byte if needed

    inline expected<TypeLayout> analyze_layout(InitialContext& ctx, ebm::TypeRef type);

    // The layout of the struct itself, also of one that contains itself
    inline expected<TypeLayout> analyze_struct_layout(InitialContext& ctx, ebm::TypeRef type, ebm::StatementRef id) {
        auto& context = *ctx.config().layout_context;
        if (auto found = context.get_struct_layout(id)) {
            return TypeLayout(type, found->size);
        }
        MAYBE(struct_stmt, ctx.get(id));
        if (struct_stmt.body.kind != ebm::StatementKind::STRUCT_DECL) {
            return ebmgen::unexpect_error("type id does not refer to a struct");
        }
        for (auto& in_progress : context.structs_in_progress) {
            if (in_progress == id) {
                return ebmgen::unexpect_error("{} contains itself, but its type is not a recursive one", ctx.identifier(id));
            }
        }
        context.structs_in_progress.push_back(id);
        const auto leave = futils::helper::defer([&] {
            context.structs_in_progress.pop_back();
        });
        StructLayout layout;
        layout.type = type;
        layout.struct_ref = id;
        MAYBE(field_list, struct_stmt.body.struct_decl());
        auto res = handle_fields(ctx, field_list.fields, true, [&](ebm::StatementRef field_ref, const ebm::Statement& field) -> ebmgen::expected<void> {
            if (is_whole_input_field(ctx, field_ref)) {
                return {};  // the interpreter has the whole input itself
            }
            MAYBE(field_body, field.body.field_decl());
            MAYBE(field_type_layout, analyze_layout(ctx, field_body.field_type));
            layout.add_field(field_ref, field_type_layout);
            return {};
        });
        if (!res) {
            return ebmgen::unexpect_error(std::move(res.error()));
        }
        const auto size = layout.size;
        context.add_struct_layout(id, std::move(layout));
        return TypeLayout(type, size);
    }

    // A place of the type of a format that contains itself holds, as the place of a vector,
    // the index of its bytes: 0 when they are not made yet.
    inline bool is_recursive_struct(auto&& ctx, ebm::TypeRef type) {
        return ctx.get_kind(type) == ebm::TypeKind::RECURSIVE_STRUCT;
    }

    // The size of an object of the type, not of the place that refers to it
    inline expected<size_t> object_size(InitialContext& ctx, ebm::TypeRef type) {
        MAYBE(layout, analyze_layout(ctx, type));
        if (!is_recursive_struct(ctx, type)) {
            return layout.size;
        }
        MAYBE(id, ctx.get_field<"body.id">(type));
        MAYBE(object_layout, analyze_struct_layout(ctx, type, from_weak(id)));
        return object_layout.size;
    }

    // Makes the layouts that waited for the end of the struct that refers to them
    inline expected<void> analyze_pending_structs(InitialContext& ctx) {
        auto& context = *ctx.config().layout_context;
        while (context.structs_in_progress.empty() && !context.pending_recursive_structs.empty()) {
            auto pending = context.pending_recursive_structs.back();
            context.pending_recursive_structs.pop_back();
            MAYBE_VOID(made, object_size(ctx, pending));
        }
        return {};
    }

    inline expected<TypeLayout> analyze_layout(InitialContext& ctx, ebm::TypeRef type) {
        auto& context = *ctx.config().layout_context;
        MAYBE(type_stmt, ctx.get(type));
        if (auto found = context.get_type_layout(type)) {
            return *found;
        }
        if (auto size = type_stmt.body.size()) {
            auto bit = size->value();  // currently, align up to byte, so size must be multiple of 8
            bit = (bit + 7) & ~7;
            TypeLayout layout(type, bit / 8);
            context.add_type_layout(type, layout);
            if (type_stmt.body.kind == ebm::TypeKind::UINT && size->value() == 8) {
                context.set_u8_type(type);
            }
            return layout;
        }
        if (type_stmt.body.kind == ebm::TypeKind::BOOL) {
            TypeLayout layout(type, 1);
            context.add_type_layout(type, layout);
            return layout;
        }
        if (auto base_type = type_stmt.body.base_type()) {  // enum
            MAYBE(base_layout, analyze_layout(ctx, *base_type));
            context.add_type_layout(type, base_layout);
            return base_layout;
        }
        if (auto length = type_stmt.body.length()) {
            MAYBE(element_type, type_stmt.body.element_type());
            MAYBE(element_layout, analyze_layout(ctx, element_type));
            auto bit = element_layout.size * 8 * length->value();  // currently, align up to byte, so size must be multiple of 8
            bit = (bit + 7) & ~7;
            TypeLayout layout(type, bit / 8);
            context.add_type_layout(type, layout);
            context.add_array_layout(
                type,
                ArrayLayout{
                    .element_type = element_layout,
                    .length = static_cast<size_t>(length->value()),
                    .size = layout.size,
                });
            return layout;
        }
        if (auto elem = type_stmt.body.element_type()) {  // vector
            MAYBE(element_layout, analyze_layout(ctx, *elem));
            // we use pointer of 4 byte, which is mostly enough for our use case and can save memory compared
            // to 8 byte pointer, but it can be changed to 8 byte if needed
            TypeLayout pointer_layout(type, pointer_size);
            context.add_type_layout(type, pointer_layout);
            context.add_vector_layout(
                type,
                VectorLayout{
                    .element_type = element_layout,
                });
            return pointer_layout;
        }
        if (auto id = type_stmt.body.id()) {
            if (type_stmt.body.kind == ebm::TypeKind::RECURSIVE_STRUCT) {
                TypeLayout place(type, pointer_size);
                context.add_type_layout(type, place);
                context.pending_recursive_structs.push_back(type);
                MAYBE_VOID(pending, analyze_pending_structs(ctx));
                return place;
            }
            MAYBE(layout, analyze_struct_layout(ctx, type, from_weak(*id)));
            context.add_type_layout(type, layout);
            MAYBE_VOID(pending, analyze_pending_structs(ctx));
            return layout;
        }
        if (auto struct_union = type_stmt.body.struct_union_desc()) {
            std::vector<TypeLayout> variant_layouts;
            size_t max_size = 0;
            for (auto& member : struct_union->variant_desc.members.container) {
                MAYBE(member_layout, analyze_layout(ctx, member));
                if (member_layout.size > max_size) {
                    max_size = member_layout.size;
                }
                variant_layouts.push_back(member_layout);
            }
            if (variant_layouts.size() >= 0xffff) {
                return ebmgen::unexpect_error("a union with {} cases is not supported", variant_layouts.size());
            }
            TypeLayout layout(type, max_size + union_case_size);
            context.add_type_layout(type, layout);
            context.add_union_layout(type, UnionLayout{
                                               .variants = std::move(variant_layouts),
                                               .size = layout.size,
                                           });
            // Store the lowered match statement ref for selector compilation
            if (!is_nil(struct_union->lowered_match_statement.id)) {
                context.add_struct_union_match_stmt(type, struct_union->lowered_match_statement.id);
            }
            return layout;
        }
        if (auto variants = type_stmt.body.variant_desc()) {
            std::vector<TypeLayout> variant_layouts;
            size_t max_size = 0;
            for (auto& variant_type : variants->members.container) {
                MAYBE(variant_layout, analyze_layout(ctx, variant_type));
                if (variant_layout.size > max_size) {
                    max_size = variant_layout.size;
                }
                variant_layouts.push_back(variant_layout);
            }
            // currently, align up to byte, so size must be multiple of 8
            size_t bit = max_size * 8;
            bit = (bit + 7) & ~7;
            TypeLayout layout(type, bit / 8);
            context.add_type_layout(type, layout);
            context.add_union_layout(type, UnionLayout{
                                               .variants = std::move(variant_layouts),
                                               .size = layout.size,
                                           });
            return layout;
        }
        return ebmgen::unexpect_error("unable to analyze layout for type {}", to_string(type_stmt.body.kind));
    }

    struct ObjectRef {
        ebm::TypeRef type;
        futils::view::wvec raw_object;

        constexpr ObjectRef() = default;

        constexpr ObjectRef(ebm::TypeRef type, futils::view::wvec raw_object)
            : type(type), raw_object(raw_object) {}
    };

    struct LayoutAccess {
       private:
        InitialContext& ctx;

        auto& context() {
            return *ctx.config().layout_context;
        }

       public:
        LayoutAccess(InitialContext& ctx)
            : ctx(ctx) {}
        expected<TypeLayout> get_type_layout(ebm::TypeRef type) {
            auto layout = context().get_type_layout(type);
            if (!layout) {
                return ebmgen::unexpect_error("type layout not found");
            }
            return *layout;
        }

        expected<TypeLayout> get_struct_layout(ebm::StatementRef struct_ref) {
            auto layout = context().struct_layouts.find(struct_ref);
            if (layout == context().struct_layouts.end()) {
                return ebmgen::unexpect_error("struct layout not found");
            }
            return TypeLayout(layout->second.type, layout->second.size);
        }

        StructLayout* get_struct_layout_detail(ebm::TypeRef type) {
            if (auto type_stmt = ctx.get_field<"body.id">(type)) {
                return get_struct_layout_detail(from_weak(*type_stmt));
            }
            return nullptr;
        }

        StructLayout* get_struct_layout_detail(ebm::StatementRef struct_ref) {
            auto layout = context().struct_layouts.find(struct_ref);
            if (layout == context().struct_layouts.end()) {
                return nullptr;
            }
            return &layout->second;
        }

        expected<ObjectRef> read_member(ObjectRef target, ebm::StatementRef field_ref) {
            MAYBE(field_parent, ctx.get_field<"field_decl">(field_ref));
            auto found = context().struct_layouts.find(from_weak(field_parent.parent_struct));
            if (found == context().struct_layouts.end()) {
                return ebmgen::unexpect_error("struct layout not found for field");
            }
            for (auto& field_layout : found->second.fields) {
                if (field_layout.field == field_ref) {
                    auto got = target.raw_object.substr(field_layout.offset, field_layout.type.size);
                    if (got.size() != field_layout.type.size) {
                        return ebmgen::unexpect_error("field size does not match layout size");
                    }
                    return ObjectRef(field_layout.type.type, got);
                }
            }
            return ebmgen::unexpect_error("field not found in struct layout");
        }

        expected<TypeLayout> get_u8_n_array(size_t length) {
            auto it = context().array_layout_reverse_lookup.find(std::make_pair(length, context().u8_type));
            if (it == context().array_layout_reverse_lookup.end()) {
                return ebmgen::unexpect_error("u8 array layout not found for length {}", length);
            }
            auto array_type = it->second;
            auto layout = context().get_type_layout(array_type);
            if (!layout) {
                return ebmgen::unexpect_error("type layout not found for u8 array of length {}", length);
            }
            return *layout;
        }

        expected<TypeLayout> get_array_element_type(ebm::TypeRef array_type) {
            auto layout = context().array_layouts.find(array_type);
            if (layout == context().array_layouts.end()) {
                return ebmgen::unexpect_error("array layout not found");
            }
            return layout->second.element_type;
        }

        expected<TypeLayout> get_vector_element_type(ebm::TypeRef vector_type) {
            auto layout = context().vector_layouts.find(vector_type);
            if (layout == context().vector_layouts.end()) {
                return ebmgen::unexpect_error("vector layout not found");
            }
            return layout->second.element_type;
        }

        UnionLayout* get_union_layout(ebm::TypeRef type) {
            auto it = context().union_layouts.find(type);
            if (it == context().union_layouts.end()) return nullptr;
            return &it->second;
        }

        ebm::StatementRef* get_struct_union_selector_fn(ebm::TypeRef type) {
            return context().get_struct_union_selector_fn(type);
        }

        ebm::StatementRef* get_vector_length_fn(ebm::TypeRef type) {
            return context().get_vector_length_fn(type);
        }
    };

    struct LayoutScratch {
        futils::binary::flags_t<std::uint64_t, 32, 32> scratch;
        bits_flag_alias_method(scratch, 0, offset);
        bits_flag_alias_method(scratch, 1, size);
    };

    // Which case of the union a type is, from 0
    inline expected<size_t> union_case_index(auto&& ctx, ebm::TypeRef union_type, ebm::TypeRef case_type) {
        MAYBE(desc, ctx.template get_field<"struct_union_desc">(union_type));
        MAYBE(case_struct, ctx.template get_field<"body.id">(case_type));
        const auto& members = desc.variant_desc.members.container;
        for (size_t i = 0; i < members.size(); i++) {
            auto member = ctx.template get_field<"body.id">(members[i]);
            if (member && get_id(*member) == get_id(case_struct)) {
                return i;
            }
        }
        return ebmgen::unexpect_error("the type is not a case of the union");
    }

    // After an instruction that pushed a place: when it refers to its object, pushes the object instead
    inline expected<void> load_recursive_object(InitialContext& ctx, ebm::TypeRef type, const std::string& str_repr) {
        if (!is_recursive_struct(ctx, type)) {
            return {};
        }
        MAYBE(size, object_size(ctx, type));
        ctx.config().env.add_instruction({.op = ebm::OpCode::NOP}, str_repr, recursive_object_flag | size, type);
        return {};
    }
}  // namespace ebm2rmw
