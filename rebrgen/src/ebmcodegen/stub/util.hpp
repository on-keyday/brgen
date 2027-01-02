/*license*/
#pragma once
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <format>
#include <functional>
#include <optional>
#include <string>
#include <ebm/extended_binary_module.hpp>
#include <ebmgen/common.hpp>
#include <string_view>
#include <type_traits>
#include "ebmgen/access.hpp"
#include "helper/template_instance.h"
#include "ebmgen/mapping.hpp"
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include "core/ast/line_map.h"
#include "code_writer.hpp"
#include "context.hpp"
#include "url.hpp"
#include "helper/scoped.h"  // temporary added here

// expands macro argument (e.g. CODEGEN_NAMESPACE) before stringification
#define EBMCG_STRINGIFY_IMPL(x) #x
#define EBMCG_STRINGIFY(x) EBMCG_STRINGIFY_IMPL(x)

namespace ebmcodegen::util {

    template <class T>
    concept has_to_writer = requires(T t) {
        { t.to_writer() };
    };

    template <class CodeWriter>
    auto code_write(auto&&... args) {
        static_assert(!(... || futils::helper::is_template_instance_of<std::decay_t<decltype(args)>, futils::helper::either::expected>), "Unexpected expected<> in code_write. Please unwrap it first.");
        static_assert(!(... || std::is_integral_v<std::decay_t<decltype(args)>>), "Integral types are not supported in code_write. Please convert them to string");
        static_assert(!(... || has_to_writer<decltype(args)>), "Result type is not supported in code_write. Please convert using to_writer()");
        CodeWriter w;
        w.write(std::forward<decltype(args)>(args)...);
        return w;
    }

    template <class CodeWriter>
    auto code_write(ebm::AnyRef loc, auto&&... args) {
        static_assert(!(... || futils::helper::is_template_instance_of<std::decay_t<decltype(args)>, futils::helper::either::expected>), "Unexpected expected<> in code_write. Please unwrap it first.");
        static_assert(!(... || std::is_integral_v<std::decay_t<decltype(args)>>), "Integral types are not supported in code_write. Please convert them to string");
        CodeWriter w;
        w.write_with_loc(loc, std::forward<decltype(args)>(args)...);
        return w;
    }

    template <class CodeWriter>
    auto code_writeln(auto&&... args) {
        static_assert(!(... || futils::helper::is_template_instance_of<std::decay_t<decltype(args)>, futils::helper::either::expected>), "Unexpected expected<> in code_writeln. Please unwrap it first.");
        static_assert(!(... || std::is_integral_v<std::decay_t<decltype(args)>>), "Integral types are not supported in code_writeln. Please convert them to string");
        CodeWriter w;
        w.writeln(std::forward<decltype(args)>(args)...);
        return w;
    }

    template <class CodeWriter>
    auto code_writeln(ebm::AnyRef loc, auto&&... args) {
        static_assert(!(... || futils::helper::is_template_instance_of<std::decay_t<decltype(args)>, futils::helper::either::expected>), "Unexpected expected<> in code_writeln. Please unwrap it first.");
        static_assert(!(... || std::is_integral_v<std::decay_t<decltype(args)>>), "Integral types are not supported in code_writeln. Please convert them to string");
        CodeWriter w;
        w.writeln_with_loc(loc, std::forward<decltype(args)>(args)...);
        return w;
    }

    template <class CodeWriter>
    auto code_joint_write(auto&& joint, auto&& vec) {
        CodeWriter w;
        bool first = true;
        using T = std::decay_t<decltype(vec)>;
        for (auto&& v : vec) {
            if (!first) {
                w.write(joint);
            }
            w.write(v);
            first = false;
        }
        return w;
    }

    template <class CodeWriter>
    auto code_joint_write(auto&& joint, size_t count, auto&& func) {
        CodeWriter w;
        bool first = true;
        for (size_t i = 0; i < count; ++i) {
            if (!first) {
                w.write(joint);
            }
            if constexpr (std::is_invocable_v<decltype(func), size_t>) {
                w.write(func(i));
            }
            else {
                w.write(func);
            }
            first = false;
        }
        return w;
    }

    template <class CodeWriter>
    auto code_joint_write(ebm::AnyRef loc, auto&&... vec) {
        CodeWriter w;
        auto loc_scope = w.with_loc_scope(loc);
        w.write(code_joint_write<CodeWriter>(std::forward<decltype(vec)>(vec)...));
        return w;
    }

    // Join fallible per-element writers with a separator: fn(elem) returns an
    // expected<> (Result or CodeWriter); the first failing element aborts the
    // whole join. Use this instead of a hand-rolled `bool first` loop when the
    // element rendering can fail (e.g. ctx.visit); the infallible variant is
    // code_joint_write/SEPARATED above.
    template <class CodeWriter>
    ebmgen::expected<CodeWriter> try_joint_write(auto&& joint, auto&& container, auto&& fn) {
        CodeWriter w;
        bool first = true;
        for (auto&& elem : container) {
            MAYBE(part, fn(elem));
            if (!first) {
                w.write(joint);
            }
            first = false;
            if constexpr (has_to_writer<decltype(part)>) {
                w.write(part.to_writer());
            }
            else {
                w.write(std::move(part));
            }
        }
        return w;
    }

#define CODE(...) (code_write<CodeWriter>(__VA_ARGS__))
#define CODELINE(...) (code_writeln<CodeWriter>(__VA_ARGS__))

#define SEPARATED(...) (code_joint_write<CodeWriter>(__VA_ARGS__))
#define TRY_SEPARATED(...) (try_joint_write<CodeWriter>(__VA_ARGS__))

    // remove top level brace
    inline std::string tidy_condition_brace(std::string&& brace) {
        if (brace.starts_with("(") && brace.ends_with(")")) {
            // check it is actually a brace
            // for example, we may encounter (1 + 1) + (2 + 2)
            // so ensure that brace is actually (<expr>)
            size_t level = 0;
            for (size_t i = 0; i < brace.size(); ++i) {
                if (brace[i] == '(') {
                    ++level;
                }
                else if (brace[i] == ')') {
                    --level;
                }
                if (level == 0) {
                    if (i == brace.size() - 1) {
                        // the last char is the matching ')'
                        brace = brace.substr(1, brace.size() - 2);
                        return std::move(brace);
                    }
                    break;  // not a top-level brace
                }
            }
        }
        return std::move(brace);
    }

    inline std::string tidy_condition_brace(const std::string& brace) {
        return tidy_condition_brace(std::string(brace));
    }

    ebmgen::expected<CodeWriter> get_size_str(auto&& ctx, const ebm::Size& s) {
        if (auto size = s.size()) {
            return CODE(std::format("{}", size->value()));
        }
        else if (auto ref = s.ref()) {
            MAYBE(expr, visit_Expression(ctx, *ref));
            return expr.to_writer();
        }
        return ebmgen::unexpect_error("unsupported size: {}", to_string(s.unit));
    }

    // The length before its conversion to the type of sizes and counters, if it is an
    // unsigned integer of `min_bits` or more: such a one may not fit in the integer type
    // the target language uses for sizes.
    ebmgen::expected<std::optional<ebm::ExpressionRef>> find_unsigned_length(auto&& ctx, ebm::ExpressionRef length, size_t min_bits) {
        ebmgen::MappingTable& m = get_visitor(ctx).module_;
        for (;;) {
            MAYBE(expr, m.get_expression(length));
            MAYBE(type, m.get_type(expr.body.type));
            const ebm::Type* int_type = &type;
            if (auto base = type.body.base_type(); base && type.body.kind == ebm::TypeKind::ENUM && !is_nil(*base)) {
                MAYBE(base_type, m.get_type(*base));
                int_type = &base_type;
            }
            if (int_type->body.kind == ebm::TypeKind::UINT) {
                if (int_type->body.size()->value() >= min_bits) {
                    return length;
                }
                return std::nullopt;
            }
            auto cast = expr.body.type_cast_desc();
            if (!cast || int_type->body.kind == ebm::TypeKind::INT) {
                return std::nullopt;
            }
            length = cast->source_expr;
        }
    }

    ebmgen::expected<size_t> get_type_size_bit(auto&& ctx, ebm::TypeRef type_ref) {
        ebmgen::MappingTable& m = get_visitor(ctx).module_;
        MAYBE(type, m.get_type(type_ref));
        if (auto size = type.body.size()) {
            return size->value();
        }
        if (auto element_type_ref = type.body.element_type()) {
            if (auto length = type.body.length()) {
                MAYBE(element_size, get_type_size_bit(ctx, *element_type_ref));
                return element_size * length->value();
            }
        }
        if (auto base_type_ref = type.body.base_type()) {
            MAYBE(base_size, get_type_size_bit(ctx, *base_type_ref));
            return base_size;
        }
        if (auto id = type.body.id()) {
            MAYBE(stmt, m.get_statement(*id));
            if (auto struct_decl = stmt.body.struct_decl()) {
                if (auto size = struct_decl->size()) {
                    if (size->unit == ebm::SizeUnit::BIT_FIXED) {
                        MAYBE(val, size->size());
                        return val.value();
                    }
                    if (size->unit == ebm::SizeUnit::BYTE_FIXED) {
                        MAYBE(val, size->size());
                        return val.value() * 8;
                    }
                }
            }
        }
        return ebmgen::unexpect_error("cannot determine size of type");
    }

    // do_div(x,x_scale,y) returns (x*x_scale)/y
    ebmgen::expected<CodeWriter> get_element_count(auto&& ctx, ebm::TypeRef array_type, const ebm::Size& s, auto&& do_div) {
        if (s.unit == ebm::SizeUnit::DYNAMIC || s.unit == ebm::SizeUnit::UNKNOWN) {
            return ebmgen::unexpect_error("Dynamic or unknown size is not supported for getting element size");
        }
        if (s.unit == ebm::SizeUnit::ELEMENT_FIXED || s.unit == ebm::SizeUnit::ELEMENT_DYNAMIC) {
            return get_size_str(ctx, s);
        }
        MAYBE(size_str, get_size_str(ctx, s));
        ebmgen::MappingTable& m = get_visitor(ctx).module_;
        auto element_type = ebmgen::access_field<"element_type">(m, array_type);
        if (!element_type) {
            return ebmgen::unexpect_error("array type does not have element type");
        }
        MAYBE(element_size_bit, get_type_size_bit(ctx, *element_type));
        if (element_size_bit == 0) {
            return ebmgen::unexpect_error("element size cannot be determined or is zero, maybe bug");
        }
        if (s.unit == ebm::SizeUnit::BIT_FIXED || s.unit == ebm::SizeUnit::BIT_DYNAMIC) {
            return do_div(size_str, 1, CODE(std::format("{}", element_size_bit)));
        }
        if (s.unit == ebm::SizeUnit::BYTE_FIXED || s.unit == ebm::SizeUnit::BYTE_DYNAMIC) {
            if (element_size_bit % 8 != 0) {  // for case [4]u4 /* 2byte*/
                return do_div(size_str, 8, CODE(std::format("{}", element_size_bit)));
            }
            if (element_size_bit == 8) {
                return size_str;
            }
            return do_div(size_str, 1, CODE(std::format("{}", element_size_bit / 8)));
        }
        return ebmgen::unexpect_error("unsupported size unit for getting element size: {}", to_string(s.unit));
    }

    ebmgen::expected<CodeWriter> get_element_count_default(auto&& ctx, ebm::TypeRef array_type, const ebm::Size& s, const char* mul = "*", const char* div = "/") {
        return get_element_count(ctx, array_type, s, [&](auto&& x, size_t scale, auto&& y) {
            if (scale != 1) {
                return CODE("((", x, mul, std::to_string(scale), ")", div, y, ")");
            }
            return CODE("(", x, div, y, ")");
        });
    }

    auto as_IDENTIFIER(auto&& visitor, ebm::StatementRef stmt) {
        ebm::Expression expr;
        expr.body.kind = ebm::ExpressionKind::IDENTIFIER;
        expr.body.id(to_weak(stmt));
        return visit_Expression(visitor, expr);
    }

    auto as_DEFAULT_VALUE(auto&& visitor, ebm::TypeRef typ) {
        ebm::Expression expr;
        expr.body.kind = ebm::ExpressionKind::DEFAULT_VALUE;
        expr.body.type = typ;
        return visit_Expression(visitor, expr);
    }

    // 0: most outer last index: most inner
    ebmgen::expected<std::vector<const ebm::Type*>> get_type_tree(auto&& ctx, ebm::TypeRef type_ref) {
        ebmgen::MappingTable& m = get_visitor(ctx).module_;
        MAYBE(type, m.get_type(type_ref));
        std::vector<const ebm::Type*> result;
        result.push_back(&type);
        const ebm::Type* current_type = &type;
        while (true) {
            switch (current_type->body.kind) {
                case ebm::TypeKind::PTR: {
                    MAYBE(pointee_type_ref, current_type->body.pointee_type());
                    MAYBE(pointee_type, m.get_type(pointee_type_ref));
                    result.push_back(&pointee_type);
                    current_type = &pointee_type;
                    break;
                }
                case ebm::TypeKind::OPTIONAL: {
                    MAYBE(inner_type_ref, current_type->body.inner_type());
                    MAYBE(inner_type, m.get_type(inner_type_ref));
                    result.push_back(&inner_type);
                    current_type = &inner_type;
                    break;
                }
                case ebm::TypeKind::ARRAY:
                case ebm::TypeKind::VECTOR: {
                    MAYBE(element_type_ref, current_type->body.element_type());
                    MAYBE(element_type, m.get_type(element_type_ref));
                    result.push_back(&element_type);
                    current_type = &element_type;
                    break;
                }
                case ebm::TypeKind::RANGE: {
                    MAYBE(value_type_ref, current_type->body.base_type());
                    MAYBE(value_type, m.get_type(value_type_ref));
                    result.push_back(&value_type);
                    current_type = &value_type;
                    break;
                }
                case ebm::TypeKind::ENUM: {
                    auto base_type_ref = *current_type->body.base_type();
                    if (is_nil(base_type_ref)) {
                        return result;
                    }
                    else {
                        MAYBE(base_type, m.get_type(base_type_ref));
                        result.push_back(&base_type);
                        current_type = &base_type;
                        break;
                    }
                }
                default: {
                    return result;
                }
            }
        }
        return result;
    }

    struct DefaultValueOption {
        std::string_view object_init = "{}";
        std::string_view vector_init = "[]";
        std::string_view bytes_init;
        std::string_view pointer_init = "nullptr";
        std::string_view optional_init = "std::nullopt";
        std::string_view union_init = "{}";  // the storage of a union that holds none of the arms
        std::string_view encoder_return_init = "{}";
        std::string_view decoder_return_init = "{}";
    };

    enum class BytesType {
        both,
        array,
        vector,
    };

    // ADR 0039: path of the has_absolute_offset flag on a coder input type.
    constexpr auto has_absolute_offset_type = "io_input_desc.has_absolute_offset";

    // ADR 0039: true when the io stream's input type is flagged has_absolute_offset,
    // i.e. lower_runtime_state threaded a RuntimeState companion through the
    // enclosing function (parameter/local name is always `runtime_state`).
    // io_ref may be the coder input parameter or a subrange io variable.
    // The offset *increment* emission stays per-backend (ADR 0008/0039).
    constexpr bool has_absolute_offset(auto&& ctx, ebm::StatementRef io_ref) {
        auto typ = ctx.template get_field<"param_decl.param_type">(io_ref);
        if (!typ) {
            typ = ctx.template get_field<"var_decl.var_type">(io_ref);
        }
        return ctx.template get_field<has_absolute_offset_type>(typ) == true;
    }

    // ADR 0008/0039: emit the backend's `runtime_state.offset += <size>` line
    // after an IO operation when the stream is gated by has_absolute_offset
    // (lower_runtime_state threaded the RuntimeState companion; the stream's
    // own cursor stays view-local, the companion counts absolute bytes). The
    // line's shape comes from the runtime_offset_add_prefix/suffix config
    // knobs; the gate + emit skeleton is shared here.
    void append_runtime_offset(auto&& ctx, ebm::StatementRef io_ref, auto& w, auto&& size_expr) {
        if (has_absolute_offset(ctx, io_ref)) {
            w.writeln(ctx.config().runtime_offset_add_prefix, size_expr, ctx.config().runtime_offset_add_suffix);
        }
    }

    std::optional<BytesType> is_bytes_type(auto&& visitor, ebm::TypeRef type_ref, BytesType candidate = BytesType::both) {
        const ebmgen::MappingTable& module_ = get_visitor(visitor).module_;
        auto type = module_.get_type(type_ref);
        if (!type) {
            return std::nullopt;
        }
        std::optional<BytesType> is_candidate;
        if (candidate == BytesType::both || candidate == BytesType::vector) {
            if (type->body.kind == ebm::TypeKind::VECTOR) {
                is_candidate = BytesType::vector;
            }
        }
        if (candidate == BytesType::both || candidate == BytesType::array) {  // for backward compatibility
            if (type->body.kind == ebm::TypeKind::ARRAY) {
                is_candidate = BytesType::array;
            }
        }
        if (is_candidate) {
            auto elem_type_ref = type->body.element_type();
            if (!elem_type_ref) {
                return std::nullopt;
            }
            auto elem_type = module_.get_type(*elem_type_ref);
            if (elem_type && elem_type->body.kind == ebm::TypeKind::UINT && elem_type->body.size() && elem_type->body.size()->value() == 8) {
                return is_candidate;
            }
        }
        return std::nullopt;
    }

    ebmgen::expected<std::string> get_default_value(auto&& visitor, ebm::TypeRef ref, const DefaultValueOption& option = {}) {
        const ebmgen::MappingTable& module_ = get_visitor(visitor).module_;
        MAYBE(type, module_.get_type(ref));
        switch (type.body.kind) {
            case ebm::TypeKind::INT:
            case ebm::TypeKind::UINT:
            case ebm::TypeKind::USIZE:  // e.g. RuntimeState.offset (ADR 0039)
            case ebm::TypeKind::FLOAT: {
                ebm::Expression int_literal;
                int_literal.body.kind = ebm::ExpressionKind::LITERAL_INT;
                int_literal.body.int_value(*ebmgen::varint(0));
                MAYBE(val, visit_Expression(visitor, int_literal));
                return val.to_string();
            }
            case ebm::TypeKind::BOOL: {
                ebm::Expression bool_literal;
                bool_literal.body.kind = ebm::ExpressionKind::LITERAL_BOOL;
                bool_literal.body.bool_value(0);
                MAYBE(val, visit_Expression(visitor, bool_literal));
                return val.to_string();
            }
            case ebm::TypeKind::ENUM:
            case ebm::TypeKind::STRUCT:
            case ebm::TypeKind::RECURSIVE_STRUCT: {
                MAYBE(ident, visit_Type(visitor, ref));
                return std::format("{}{}", ident.to_string(), option.object_init);
            }
            case ebm::TypeKind::ARRAY:
            case ebm::TypeKind::VECTOR: {
                MAYBE(elem_type_ref, type.body.element_type());
                MAYBE(elem_type, module_.get_type(elem_type_ref));
                if (elem_type.body.kind == ebm::TypeKind::UINT && elem_type.body.size() && elem_type.body.size()->value() == 8) {
                    if (option.bytes_init.size()) {
                        return std::format("{}", option.bytes_init);
                    }
                    // use default vector init
                }
                return std::format("{}", option.vector_init);
            }
            case ebm::TypeKind::PTR: {
                return std::string(option.pointer_init);
            }
            case ebm::TypeKind::OPTIONAL: {
                return std::string(option.optional_init);
            }
            case ebm::TypeKind::STRUCT_UNION: {
                return std::string(option.union_init);
            }
            case ebm::TypeKind::ENCODER_RETURN: {
                return std::string(option.encoder_return_init);
            }
            case ebm::TypeKind::DECODER_RETURN: {
                return std::string(option.decoder_return_init);
            }
            default: {
                return ebmgen::unexpect_error("unsupported default: {}", to_string(type.body.kind));
            }
        }
    }

    ebmgen::expected<std::string> get_bool_literal(auto&& visitor, bool v) {
        ebm::Expression bool_literal;
        bool_literal.body.kind = ebm::ExpressionKind::LITERAL_BOOL;
        bool_literal.body.bool_value(v ? 1 : 0);
        MAYBE(expr, visit_Expression(visitor, bool_literal));
        return expr.to_string();
    }

    std::string join(auto&& joint, auto&& vec) {
        std::string result;
        bool first = true;
        for (auto&& v : vec) {
            if (!first) {
                result += joint;
            }
            result += v;
            first = false;
        }
        return result;
    }

    enum class LayerState {
        root,
        as_type,
        as_expr,
    };

    // place_name_is_whole: a union case named after its place (ADR 0083) already starts with its
    // format, so, for a language that joins the layers into one name, it is not under the layers of
    // its holder (`PubSubRequest_kind_JOIN`, not `PubSubRequest_PubSubRequest_kind_JOIN`).
    ebmgen::expected<std::vector<std::pair<ebm::StatementKind, std::string>>> get_identifier_layer(auto&& ctx, ebm::StatementRef stmt, LayerState state = LayerState::root, bool place_name_is_whole = false) {
        auto& visitor = get_visitor(ctx);
        MAYBE(statement, visitor.module_.get_statement(stmt));
        if (state == LayerState::root) {
            if (statement.body.kind == ebm::StatementKind::STRUCT_DECL ||
                statement.body.kind == ebm::StatementKind::ENUM_DECL) {
                state = LayerState::as_type;
            }
            else {
                state = LayerState::as_expr;
            }
        }
        auto ident = visitor.module_.get_associated_identifier(stmt);
        std::vector<std::pair<ebm::StatementKind, std::string>> layers;
        if (const ebm::StructDecl* decl = statement.body.struct_decl()) {
            if (auto related_varint = decl->related_variant(); related_varint && !(place_name_is_whole && state == LayerState::as_type && visitor.module_.location_name(get_id(stmt)))) {
                MAYBE(type, visitor.module_.get_type(*related_varint));
                MAYBE(desc, type.body.struct_union_desc());
                MAYBE(upper_layers, get_identifier_layer(visitor, from_weak(desc.related_field), state, place_name_is_whole));
                layers.insert(layers.end(), upper_layers.begin(), upper_layers.end());
                if (state == LayerState::as_expr) {
                    return layers;
                }
            }
        }
        if (const ebm::FieldDecl* field = statement.body.field_decl()) {
            if (!is_nil(field->parent_struct)) {
                MAYBE(upper_layers, get_identifier_layer(visitor, from_weak(field->parent_struct), state, place_name_is_whole));
                layers.insert(layers.end(), upper_layers.begin(), upper_layers.end());
            }
            if (state == LayerState::as_type) {
                return layers;
            }
        }
        if (const ebm::PropertyDecl* prop = statement.body.property_decl()) {
            if (!is_nil(prop->parent_format)) {
                MAYBE(upper_layers, get_identifier_layer(visitor, from_weak(prop->parent_format), state, place_name_is_whole));
                layers.insert(layers.end(), upper_layers.begin(), upper_layers.end());
            }
            if (state == LayerState::as_type) {
                return layers;
            }
        }
        layers.emplace_back(statement.body.kind, ident);
        return layers;
    }

    ebmgen::expected<std::string> get_identifier_layer_str(auto&& ctx, ebm::StatementRef stmt, std::string_view joint = "::", LayerState state = LayerState::root, bool place_name_is_whole = false) {
        MAYBE(layers, get_identifier_layer(ctx, stmt, state, place_name_is_whole));
        std::vector<std::string> layer_strs;
        for (auto& [kind, name] : layers) {
            layer_strs.push_back(name);
        }
        return join(joint, layer_strs);
    }

    // The same for the text of an error: a name that the language does not take is the one of the .bgn
    ebmgen::expected<std::string> get_source_layer_str(auto&& ctx, ebm::StatementRef stmt) {
        auto& module_ = get_visitor(ctx).module_;
        MAYBE(layers, get_identifier_layer(ctx, stmt));
        std::vector<std::string> names;
        for (auto& [kind, name] : layers) {
            names.push_back(name);
            for (const auto& [id, source] : ctx.config().names_of_source) {
                auto ident = module_.get_identifier(ebm::IdentifierRef{id});
                if (ident && ident->body.data == name) {
                    names.back() = source;
                    break;
                }
            }
        }
        return join("::", names);
    }

    // The path that names an error (ADR 0074): the names as written in the .bgn, not those of the
    // language. A field is `Format.field`, a field in a union case is named as a field of the
    // format that holds the union (the holder has no name in the .bgn), a bit group is
    // `first..last`, a member of a union in more than one case (a property) is `Format.member`, a
    // function in a format is `Format.fn`, and a format is its name. A field without a name (`:u8`,
    // `:"magic"`, the holder of a union) is its format.
    // Empty when nothing is known.
    // TODO(on-keyday): `Format[cond].field` when two cases have a field of the same name
    ebmgen::expected<std::string> error_path(auto&& ctx, ebm::StatementRef stmt) {
        auto& module_ = get_visitor(ctx).module_;
        if (is_nil(stmt)) {
            return std::string();
        }
        MAYBE(statement, module_.get_statement(stmt));
        auto bgn_name = [&](const ebm::IdentifierRef& ref) -> std::string {
            if constexpr (requires { ctx.config().names_of_source; }) {
                const auto& names = ctx.config().names_of_source;
                if (auto found = names.find(get_id(ref)); found != names.end()) {
                    return found->second;
                }
            }
            auto ident = module_.get_identifier(ref);
            return ident ? ident->body.data : std::string();
        };
        // the format that holds a struct: up from a union case to the format of its holder
        auto format_of = [&](ebm::StatementRef s) -> ebmgen::expected<ebm::StatementRef> {
            while (true) {
                MAYBE(st, module_.get_statement(s));
                MAYBE(decl, st.body.struct_decl());
                auto variant = decl.related_variant();
                if (!variant) {
                    return s;
                }
                MAYBE(type, module_.get_type(*variant));
                MAYBE(desc, type.body.struct_union_desc());
                MAYBE(holder, module_.get_statement(from_weak(desc.related_field)));
                MAYBE(holder_field, holder.body.field_decl());
                s = from_weak(holder_field.parent_struct);
            }
        };
        auto in_format = [&](ebm::StatementRef parent, std::string name) -> ebmgen::expected<std::string> {
            if (is_nil(parent)) {
                return name;
            }
            MAYBE(format, format_of(parent));
            MAYBE(format_stmt, module_.get_statement(format));
            MAYBE(decl, format_stmt.body.struct_decl());
            auto format_name = bgn_name(decl.name);
            if (name.empty() || format_name.empty()) {
                return format_name + name;
            }
            return format_name + "." + name;
        };
        if (auto field = statement.body.field_decl()) {
            return in_format(from_weak(field->parent_struct), bgn_name(field->name));
        }
        if (auto composite = statement.body.composite_field_decl()) {
            // the first and the last member that have a name (the holder of a union in the
            // group has none); a group with no named member is its format
            std::vector<std::string> named;
            ebm::StatementRef parent;
            for (auto& member : composite->fields.container) {
                MAYBE(member_stmt, module_.get_statement(member));
                MAYBE(member_field, member_stmt.body.field_decl());
                parent = from_weak(member_field.parent_struct);
                if (auto name = bgn_name(member_field.name); !name.empty()) {
                    named.push_back(std::move(name));
                }
            }
            if (is_nil(parent)) {
                return std::string();
            }
            if (named.empty()) {
                return in_format(parent, "");
            }
            return in_format(parent, named.size() == 1 ? named.front() : named.front() + ".." + named.back());
        }
        if (auto prop = statement.body.property_decl()) {
            // a member of a union in more than one case: a property of the format
            return in_format(from_weak(prop->parent_format), bgn_name(prop->name));
        }
        if (auto func = statement.body.func_decl()) {
            return in_format(from_weak(func->parent_format), bgn_name(func->name));
        }
        if (auto decl = statement.body.struct_decl()) {
            MAYBE(format, format_of(stmt));
            MAYBE(format_stmt, module_.get_statement(format));
            MAYBE(format_decl, format_stmt.body.struct_decl());
            return bgn_name(format_decl.name);
        }
        return std::string();
    }

    // The path of a read or a write (ADR 0074): what it reads is not always the field it names.
    // The bytes of a bit group are read once for all its members, so a member names its group
    // (`response..return_code`), and the read of those bytes may name the read of the first member
    // (a READ_DATA or WRITE_DATA), which is followed.
    ebmgen::expected<std::string> io_error_path(auto&& ctx, ebm::StatementRef field) {
        auto& module_ = get_visitor(ctx).module_;
        for (size_t depth = 0; depth < 4 && !is_nil(field); depth++) {
            MAYBE(stmt, module_.get_statement(field));
            const ebm::IOData* io = stmt.body.read_data() ? stmt.body.read_data() : stmt.body.write_data();
            if (io) {
                field = from_weak(io->field);
                continue;
            }
            if (auto decl = stmt.body.field_decl(); decl && decl->inner_composite()) {
                if (auto composite = decl->composite_field()) {
                    field = from_weak(*composite);
                }
            }
            break;
        }
        return error_path(ctx, field);
    }

    // The text of an error (ADR 0074): `<path>: <what>`, the same in every language. A check says
    // `check failed: <condition>`; the others say their message. The values and the offset are
    // added by each language, which knows how to print them.
    ebmgen::expected<std::string> error_text(auto&& ctx, const ebm::ErrorReport& report) {
        auto& module_ = get_visitor(ctx).module_;
        MAYBE(path, error_path(ctx, from_weak(report.related_field)));
        std::string what;
        if (auto text = module_.get_string_literal(report.check_text)) {
            what = "check failed: " + text->body.data;
        }
        else {
            MAYBE(message, module_.get_string_literal(report.message));
            what = message.body.data;
        }
        return path.empty() ? what : path + ": " + what;
    }

    auto get_struct_union_members(auto&& visitor, ebm::TypeRef variant) -> ebmgen::expected<std::vector<ebm::StatementRef>> {
        const ebmgen::MappingTable& module_ = get_visitor(visitor).module_;
        MAYBE(type, module_.get_type(variant));
        std::vector<ebm::StatementRef> result;
        if (auto struct_union_desc = type.body.struct_union_desc()) {
            auto& members = struct_union_desc->variant_desc.members;
            for (auto& mem : members.container) {
                MAYBE(member_type, module_.get_type(mem));
                MAYBE(stmt_id, member_type.body.id());
                result.push_back(stmt_id.id);
            }
        }
        return result;
    }

    auto struct_union_members(auto&& visitor, ebm::TypeRef variant) -> ebmgen::expected<std::vector<std::pair<ebm::StatementRef, std::decay_t<decltype(*visit_Statement(visitor, ebm::StatementRef{}))>>>> {
        const ebmgen::MappingTable& module_ = get_visitor(visitor).module_;
        MAYBE(type, module_.get_type(variant));
        std::vector<std::pair<ebm::StatementRef, std::decay_t<decltype(*visit_Statement(visitor, ebm::StatementRef{}))>>> result;
        if (auto struct_union_desc = type.body.struct_union_desc()) {
            auto& members = struct_union_desc->variant_desc.members;
            for (auto& mem : members.container) {
                MAYBE(member_type, module_.get_type(mem));
                MAYBE(stmt_id, member_type.body.id());
                MAYBE(stmt_str, visit_Statement(visitor, from_weak(stmt_id)));
                result.push_back({stmt_id.id, std::move(stmt_str)});
            }
        }
        return result;
    }

    // Formats written inside a struct (`inner :format:`, `x :format Item:`) are
    // listed only in the struct's nested_types, never in the program block, so the
    // generator that emits the struct has to emit them too. `emit` receives the code
    // of each nested struct, visited the usual way.
    // A named nested format is emitted under its own name next to the other types,
    // so a name that another struct or enum already has is refused with a reason.
    // Unnamed ones keep their numbered name.
    ebmgen::expected<void> visit_nested_types(auto&& ctx, const ebm::StructDecl& decl, auto&& emit) {
        auto nested = decl.nested_types();
        if (!nested) {
            return {};
        }
        for (auto& ref : nested->container) {
            MAYBE(nested_stmt, ctx.get(ref));
            auto nested_struct = nested_stmt.body.struct_decl();
            if (nested_struct && !is_nil(nested_struct->name)) {
                auto nested_name = ctx.identifier(ref);
                size_t same = 0;
                for (auto& stmt : ctx.module().module().statements) {
                    if (stmt.body.kind != ebm::StatementKind::STRUCT_DECL && stmt.body.kind != ebm::StatementKind::ENUM_DECL) {
                        continue;
                    }
                    if (ctx.identifier(stmt.id) == nested_name) {
                        same++;
                    }
                }
                if (same > 1) {
                    return ebmgen::unexpect_error("nested format {} in {} has the same type name as another type", nested_name, ctx.identifier());
                }
            }
            MAYBE(code, ctx.visit(ref));
            MAYBE_VOID(emitted, emit(code));
        }
        return {};
    }

    void convert_location_info(auto&& ctx, auto&& loc_writer) {
        auto& visitor = get_visitor(ctx);
        auto& m = visitor.module_;
        for (auto& loc : loc_writer.locs_data()) {
            const ebm::Loc* l = m.get_debug_loc(loc.loc);
            if (!l) {
                continue;
            }
            visitor.output.line_maps.push_back(brgen::ast::LineMap{

                .loc = brgen::lexer::Loc{
                    .pos = {
                        .begin = static_cast<size_t>(l->start.value()),
                        .end = static_cast<size_t>(l->end.value()),
                    },
                    .file = static_cast<size_t>(l->file_id.value()),
                    .line = static_cast<size_t>(l->line.value()),
                    .col = static_cast<size_t>(l->column.value()),
                },
                .line = loc.start.line,
            });
        }
    }

    bool is_u8(auto&& visitor, ebm::TypeRef type_ref) {
        const ebmgen::MappingTable& module_ = get_visitor(visitor).module_;
        if (auto type = module_.get_type(type_ref)) {
            if (type->body.kind == ebm::TypeKind::UINT) {
                if (auto size = type->body.size()) {
                    if (size->value() == 8) {
                        return true;
                    }
                }
            }
        }
        return false;
    }

    ebmgen::expected<void> handle_fields(auto&& ctx, const ebm::Block& fields, bool recurse_composite, auto&& callback) {
        auto& visitor = get_visitor(ctx);
        for (auto& field_ref : fields.container) {
            MAYBE(field, visitor.module_.get_statement(field_ref));
            if (auto comp = field.body.composite_field_decl()) {
                if (recurse_composite) {
                    MAYBE_VOID(res, handle_fields(ctx, comp->fields, recurse_composite, callback));
                    continue;
                }
            }
            auto result = callback(field_ref, field);
            if (!result) {
                return ebmgen::unexpect_error(std::move(result.error()));
            }
        }
        return {};
    }

    // An integer that is not a whole number of bytes starts or ends off a byte boundary when
    // it is read or written by itself: ebmgen found no byte aligned group to merge it into.
    // Fail instead of leaving the operation out of the output.
    ebmgen::expected<void> check_whole_bytes_io(auto&& ctx, const ebm::Size& size, ebm::WeakStatementRef field, std::string_view operation) {
        auto bits = size.size();
        if (!bits || size.unit != ebm::SizeUnit::BIT_FIXED || bits->value() % 8 == 0) {
            return {};
        }
        auto field_name = get_identifier_layer_str(ctx, from_weak(field));
        return ebmgen::unexpect_error("unsupported {} of {} bit(s) that is not part of a byte aligned group: {} (`ebmgen --very-slow-bit-ops` allows it for the generators that support bit-stream variants)",
                                      operation, bits->value(), field_name ? *field_name : "(unnamed)");
    }

    // `[1..]T` and `[..24]T` have no defined meaning. Without this a generator that does not
    // look at the length would read the rest of the input.
    ebmgen::expected<void> check_no_range_as_length(auto&& ctx) {
        for (auto& stmt : ctx.module().module().statements) {
            const ebm::IOData* io = stmt.body.read_data();
            if (!io) {
                io = stmt.body.write_data();
            }
            const ebm::ExpressionRef* size = io ? io->size.ref() : nullptr;
            if (!size) {
                continue;
            }
            auto expr = ctx.get(*size);
            while (expr && expr->body.type_cast_desc()) {
                expr = ctx.get(expr->body.type_cast_desc()->source_expr);
            }
            if (!expr || expr->body.kind != ebm::ExpressionKind::RANGE) {
                continue;
            }
            auto field_name = get_identifier_layer_str(ctx, from_weak(io->field));
            return ebmgen::unexpect_error("unsupported array length with a bound in {}: `[1..]` and `[..24]` have no defined meaning; use `[..]` or a length",
                                          field_name ? *field_name : "(unnamed)");
        }
        return {};
    }

    // The member of the RuntimeState struct that holds the input from where the public decode was
    // called (ADR 0061). ebmgen adds it only if a subrange has an offset.
    bool is_whole_input_field(auto&& ctx, ebm::StatementRef field) {
        auto decl = ctx.template get_field<"field_decl">(field);
        if (!decl) {
            return false;
        }
        auto name = ctx.get(decl->name);
        auto parent = ctx.template get_field<"struct_decl">(from_weak(decl->parent_struct));
        auto parent_name = parent ? ctx.get(parent->name) : nullptr;
        return name && parent_name && name->body.data == "whole_input" && parent_name->body.data == "RuntimeState";
    }

    // The value that `name :T(constant)` fixes the field to (ADR 0088): what a new object starts
    // with. It is found from the check that the decode and the encode make of it, and it is nil for
    // a field that can have other values (`T(1, 2)`, `T(1..3)`, `T(other_field)`).
    struct FixedValues {
        bool collected = false;
        std::unordered_map<std::uint64_t, ebm::ExpressionRef> values;  // by the id of the FIELD_DECL
        bool writing = false;                                          // fixed_initial_value writes one of them now
    };

    // The initial value of the top level constant `id` while the first value of a field is written:
    // for a language that declares its constants after the formats. Else nil.
    ebm::ExpressionRef constant_in_initial_value(auto&& ctx, ebm::StatementRef id) {
        auto* var = ctx.config().fixed_values.writing ? ctx.template get_field<"var_decl">(id) : nullptr;
        return var && var->decl_kind() == ebm::VariableDeclKind::CONSTANT ? var->initial_value : ebm::ExpressionRef{};
    }

    // expr itself, or the value of the constant of a function that it names: such a name cannot be
    // used where a field is declared. Nil if it is not a constant.
    ebm::ExpressionRef constant_for_declaration(auto&& ctx, ebm::ExpressionRef ref, const std::unordered_set<std::uint64_t>& globals) {
        auto expr = ctx.get(ref);
        if (!expr) {
            return {};
        }
        const auto& body = expr->body;
        auto same = [&](const ebm::ExpressionRef* part) {
            return part && get_id(constant_for_declaration(ctx, *part, globals)) == get_id(*part);
        };
        switch (body.kind) {
            case ebm::ExpressionKind::LITERAL_INT:
            case ebm::ExpressionKind::LITERAL_INT64:
            case ebm::ExpressionKind::LITERAL_BOOL:
            case ebm::ExpressionKind::LITERAL_CHAR:
            case ebm::ExpressionKind::LITERAL_STRING:
            case ebm::ExpressionKind::ENUM_MEMBER:
                return ref;
            case ebm::ExpressionKind::TYPE_CAST:
                return body.type_cast_desc() && same(&body.type_cast_desc()->source_expr) ? ref : ebm::ExpressionRef{};
            case ebm::ExpressionKind::UNARY_OP:
                return same(body.operand()) ? ref : ebm::ExpressionRef{};
            case ebm::ExpressionKind::BINARY_OP:
                return same(body.left()) && same(body.right()) ? ref : ebm::ExpressionRef{};
            case ebm::ExpressionKind::IDENTIFIER: {
                auto* var = ctx.template get_field<"var_decl">(from_weak(*body.id()));
                if (!var || var->decl_kind() != ebm::VariableDeclKind::CONSTANT) {
                    return {};
                }
                return globals.contains(get_id(*body.id())) ? ref : constant_for_declaration(ctx, var->initial_value, globals);
            }
            default:
                return {};
        }
    }

    ebm::ExpressionRef fixed_value(auto&& ctx, ebm::StatementRef field) {
        FixedValues& fixed = ctx.config().fixed_values;
        if (!fixed.collected) {
            fixed.collected = true;
            std::unordered_set<std::uint64_t> globals;
            for (auto& stmt : ctx.module().module().statements) {
                if (stmt.body.kind == ebm::StatementKind::PROGRAM_DECL) {
                    for (auto& global : stmt.body.block()->container) {
                        globals.insert(get_id(global));
                    }
                }
            }
            for (auto& stmt : ctx.module().module().statements) {
                const auto* assertion = stmt.body.assert_desc();
                if (!assertion) {
                    continue;
                }
                // a check that the .bgn writes as a statement of its own has a text
                auto lowered = ctx.template get_field<"body.if_statement">(assertion->lowered_statement.id);
                const auto* report = lowered ? ctx.template get_field<"error_report">(lowered->then_block) : nullptr;
                if (!report || !is_nil(report->check_text) || !ctx.is(ebm::StatementKind::FIELD_DECL, from_weak(report->related_field))) {
                    continue;
                }
                auto condition = ctx.get(assertion->condition.cond);
                if (!condition || condition->body.kind != ebm::ExpressionKind::BINARY_OP || *condition->body.bop() != ebm::BinaryOp::equal) {
                    continue;
                }
                // an element of an array: `x :[3]u8(9)`
                if (!ctx.is(ebm::ExpressionKind::MEMBER_ACCESS, *condition->body.left())) {
                    continue;
                }
                if (auto value = constant_for_declaration(ctx, *condition->body.right(), globals); !is_nil(value)) {
                    fixed.values.emplace(get_id(report->related_field), value);
                }
            }
        }
        auto found = fixed.values.find(get_id(field));
        return found == fixed.values.end() ? ebm::ExpressionRef{} : found->second;
    }

    // What the field starts with if it is a number, an enum or a bool that is fixed to one value, as
    // text. kept(type, text): a value of the type as the field keeps it.
    ebmgen::expected<std::optional<std::string>> fixed_initial_value(auto&& ctx, ebm::StatementRef field, auto&& kept) {
        const auto value = fixed_value(ctx, field);
        const auto* decl = ctx.template get_field<"field_decl">(field);
        if (is_nil(value) || !decl) {
            return std::nullopt;
        }
        const auto kind = ctx.get_kind(decl->field_type);
        if (kind != ebm::TypeKind::INT && kind != ebm::TypeKind::UINT && kind != ebm::TypeKind::ENUM && kind != ebm::TypeKind::BOOL && kind != ebm::TypeKind::FLOAT) {
            return std::nullopt;
        }
        ctx.config().fixed_values.writing = true;
        auto visited = ctx.visit(value);
        ctx.config().fixed_values.writing = false;
        MAYBE(text, std::move(visited));
        MAYBE(expr, ctx.get(value));
        ebmgen::expected<std::string> result = kept(expr.body.type, text.to_string());
        if (!result) {
            return ebmgen::unexpect_error(std::move(result.error()));
        }
        return std::move(*result);
    }

    ebmgen::expected<std::optional<std::string>> fixed_initial_value(auto&& ctx, ebm::StatementRef field) {
        return fixed_initial_value(ctx, field, [](ebm::TypeRef, std::string text) { return ebmgen::expected<std::string>(std::move(text)); });
    }

    // `runtime_state.offset` or `runtime_state.bit_offset`
    bool is_runtime_position(auto&& ctx, ebm::ExpressionRef ref) {
        const ebmgen::MappingTable& mapping = get_visitor(ctx).module_;
        auto access = mapping.get_expression(ref);
        auto member = access && access->body.kind == ebm::ExpressionKind::MEMBER_ACCESS ? mapping.get_expression(*access->body.member()) : nullptr;
        if (!member || member->body.kind != ebm::ExpressionKind::IDENTIFIER) {
            return false;
        }
        const auto field = from_weak(*member->body.id());
        auto decl = ctx.template get_field<"field_decl">(field);
        auto parent = decl ? ctx.template get_field<"struct_decl">(from_weak(decl->parent_struct)) : nullptr;
        auto parent_name = parent ? ctx.get(parent->name) : nullptr;
        return parent_name && parent_name->body.data == "RuntimeState" && !is_whole_input_field(ctx, field);
    }

    // the name of the RuntimeState struct in the generated code (<first format>RuntimeState, ADR 0083)
    inline std::string runtime_state_name(auto&& ctx) {
        ebmgen::MappingTable& module_ = get_visitor(ctx).module_;
        return module_.get_associated_identifier(module_.runtime_state_struct());
    }

    struct WholeInputInit {
        ebm::ExpressionRef runtime_state;
        ebm::StatementRef io;
    };

    // `runtime_state.whole_input = input` at the start of a public decode function (ADR 0061)
    std::optional<WholeInputInit> whole_input_init(auto&& ctx, ebm::ExpressionRef target, ebm::ExpressionRef value) {
        const ebmgen::MappingTable& mapping = get_visitor(ctx).module_;
        auto access = mapping.get_expression(target);
        auto input = mapping.get_expression(value);
        if (!access || !input || access->body.kind != ebm::ExpressionKind::MEMBER_ACCESS || input->body.kind != ebm::ExpressionKind::IDENTIFIER) {
            return std::nullopt;
        }
        auto member = mapping.get_expression(*access->body.member());
        if (!member || member->body.kind != ebm::ExpressionKind::IDENTIFIER || !is_whole_input_field(ctx, from_weak(*member->body.id()))) {
            return std::nullopt;
        }
        return WholeInputInit{.runtime_state = *access->body.base(), .io = from_weak(*input->body.id())};
    }

    // The bytes that `io` reads, if it is the input of `x :T(input = data)` (ADR 0070): a RuntimeState
    // for it starts at the first of them (ADR 0088). Nothing for the input of a function.
    std::optional<ebm::ExpressionRef> bytes_of_own_input(auto&& ctx, ebm::StatementRef io) {
        auto init = ctx.template get_field<"var_decl.initial_value">(io);
        if (!init) {
            return std::nullopt;
        }
        auto range_ref = ctx.template get_field<"sub_range">(*init);
        auto range = range_ref ? ctx.template get_field<"sub_byte_range">(from_weak(*range_ref)) : nullptr;
        if (!range || range->range_type != ebm::SubByteRangeType::expression || range->stream_type != ebm::StreamType::INPUT) {
            return std::nullopt;
        }
        return *range->expression();
    }

    // Whether the read of `x :T(input = data)` has a RuntimeState of its own, as it reads a subrange
    // with an offset: the bytes of data are its whole input (ADR 0088)
    bool has_own_whole_input(auto&& ctx, const ebm::SubByteRange& range) {
        if (range.range_type != ebm::SubByteRangeType::expression || range.stream_type != ebm::StreamType::INPUT) {
            return false;
        }
        auto outer = ctx.template get_field<"block">(range.io_statement);
        auto inner = outer && !outer->container.empty() ? ctx.template get_field<"block">(outer->container[0]) : nullptr;
        if (!inner) {
            return false;
        }
        for (auto& ref : inner->container) {
            auto stmt = ctx.get(ref);
            auto target = stmt ? stmt->body.target() : nullptr;
            auto value = stmt ? stmt->body.value() : nullptr;
            if (stmt && stmt->body.kind == ebm::StatementKind::ASSIGNMENT && target && value && whole_input_init(ctx, *target, *value)) {
                return true;
            }
        }
        return false;
    }

    // Whether the generated code has such a read somewhere
    bool has_own_whole_input(auto&& ctx) {
        for (auto& stmt : ctx.module().module().statements) {
            const auto* range = stmt.body.sub_byte_range();
            if (range && has_own_whole_input(ctx, *range)) {
                return true;
            }
        }
        return false;
    }

    // A public decode function that sets `whole_input`
    bool sets_whole_input(auto&& ctx, const ebm::FunctionDecl& fn) {
        auto body = ctx.get(fn.body);
        auto block = body ? body->body.block() : nullptr;
        if (!block) {
            return false;
        }
        for (auto& ref : block->container) {
            auto stmt = ctx.get(ref);
            auto target = stmt ? stmt->body.target() : nullptr;
            auto value = stmt ? stmt->body.value() : nullptr;
            if (stmt && stmt->body.kind == ebm::StatementKind::ASSIGNMENT && target && value &&
                whole_input_init(ctx, *target, *value)) {
                return true;
            }
        }
        return false;
    }

    // `..` as the length of a subrange: up to the end of the input
    bool is_subrange_to_end(auto&& ctx, const ebm::SubByteRange& range) {
        auto length = range.length();
        auto expr = length ? get_visitor(ctx).module_.get_expression(*length) : nullptr;
        return expr && expr->body.kind == ebm::ExpressionKind::RANGE;
    }

    // Whether an expression counts the bytes that are left of the input
    bool mentions_remaining_bytes(auto&& ctx, ebm::ExpressionRef ref) {
        const auto* expr = is_nil(ref) ? nullptr : get_visitor(ctx).module_.get_expression(ref);
        if (!expr) {
            return false;
        }
        if (expr->body.kind == ebm::ExpressionKind::GET_REMAINING_BYTES) {
            return true;
        }
        if (auto left = expr->body.left(), right = expr->body.right(); left && right) {
            return mentions_remaining_bytes(ctx, *left) || mentions_remaining_bytes(ctx, *right);
        }
        if (auto cast = expr->body.type_cast_desc()) {
            return mentions_remaining_bytes(ctx, cast->source_expr);
        }
        return false;
    }

    // Where the range that a subrange reads ends, for a read past its end (ADR 0074):
    enum class RangeEnd {
        // The length is known and its bytes are there: more input does not help, the data is wrong.
        fixed,
        // `x :T(input = data)` of a `data :[..]u8`: at the end of the input that data was read from,
        // which can be another range.
        end_of_parent,
        // `input.subrange(.., offset)`: at the end of the whole input, also inside of another range.
        end_of_input,
    };

    // Only for a range that is read. That the n bytes of `subrange(n)` are not there yet is a
    // shortage of the parent, and of the whole input for `subrange(n, offset)`: not of this range.
    RangeEnd range_end(auto&& ctx, const ebm::SubByteRange& range) {
        if (is_subrange_to_end(ctx, range)) {
            return RangeEnd::end_of_input;
        }
        if (range.range_type != ebm::SubByteRangeType::expression) {
            return RangeEnd::fixed;
        }
        const auto* data = ctx.template get_field<"member.body.id">(*range.expression());
        if (!data) {
            data = ctx.template get_field<"body.id">(*range.expression());
        }
        if (!data) {
            return RangeEnd::fixed;
        }
        for (auto& stmt : ctx.module().module().statements) {
            const auto* read = stmt.body.read_data();
            if (!read || get_id(read->field) != get_id(*data)) {
                continue;
            }
            if (auto size = read->size.ref(); size && mentions_remaining_bytes(ctx, *size)) {
                return RangeEnd::end_of_parent;
            }
        }
        return RangeEnd::fixed;
    }

    // The name of a kind, for the languages that write it as the EBM does
    constexpr std::string_view error_kind_name(ebm::ErrorKind kind) {
        switch (kind) {
            case ebm::ErrorKind::SHORT_INPUT:
                return "SHORT_INPUT";
            case ebm::ErrorKind::INVALID:
                return "INVALID";
            case ebm::ErrorKind::VALUE:
                return "VALUE";
            case ebm::ErrorKind::SHORT_OUTPUT:
                return "SHORT_OUTPUT";
            case ebm::ErrorKind::UNSUPPORTED:
                return "UNSUPPORTED";
            default:
                return "UNSPECIFIED";
        }
    }

    // At the start of a function: which one it is and what its input is, for the errors in it
    void enter_error_function(auto&& ctx) {
        ctx.config().error_function = ctx.func_decl.kind;
        ctx.config().error_input.clear();
        if (ctx.func_decl.kind == ebm::FunctionKind::DECODE && !ctx.func_decl.params.container.empty()) {
            ctx.config().error_input = ctx.identifier(ctx.func_decl.params.container[0]);
        }
    }

    // The kind of an error in this function: an encode has no input that could be wrong or go on
    ebm::ErrorKind error_kind_here(auto&& ctx, ebm::ErrorKind kind) {
        if (ctx.config().error_function == ebm::FunctionKind::ENCODE && (kind == ebm::ErrorKind::INVALID || kind == ebm::ErrorKind::SHORT_INPUT)) {
            return ebm::ErrorKind::VALUE;
        }
        return kind;
    }

    // The path of an error of a range: that of the first read or write in it
    ebmgen::expected<std::string> range_error_path(auto&& ctx, const ebm::SubByteRange& range) {
        std::vector<ebm::StatementRef> pending{range.io_statement};
        while (!pending.empty()) {
            const auto ref = pending.back();
            pending.pop_back();
            MAYBE(stmt, ctx.get(ref));
            if (stmt.body.read_data() || stmt.body.write_data()) {
                return io_error_path(ctx, ref);
            }
            if (auto block = stmt.body.block()) {
                pending.insert(pending.end(), block->container.rbegin(), block->container.rend());
            }
        }
        return std::string();
    }

    // The field whose bytes `input = data` reads, nil if they are not those of a field
    ebm::StatementRef range_source(auto&& ctx, const ebm::SubByteRange& range) {
        auto bytes = range.expression();
        if (!bytes || range.stream_type != ebm::StreamType::INPUT) {
            return {};
        }
        auto id = ctx.template get_field<"member.body.id">(*bytes);
        return id ? from_weak(*id) : ebm::StatementRef{};
    }

    // For the offset of an error inside of `input = data`: a decode keeps in a variable where the bytes of
    // data start in its input. One for a module, in the shared visitor (range_source_places).
    struct RangeSourcePlaces {
        // the fields that another field reads from, found at the first question
        std::optional<std::unordered_set<std::uint64_t>> sources;
        // the variables of the function that is generated
        std::vector<std::string> variables;

        static std::string variable_of(ebm::StatementRef field) {
            return std::format("_at{}", get_id(field));
        }
    };

    // The variable that gets the place of the bytes of a field that was just read, if another field is
    // read from them
    std::optional<std::string> keep_range_source_place(auto&& ctx, ebm::StatementRef field) {
        RangeSourcePlaces& places = ctx.config().range_source_places;
        if (!places.sources) {
            places.sources.emplace();
            for (auto& stmt : ctx.module().module().statements) {
                if (auto range = stmt.body.sub_byte_range()) {
                    if (auto source = range_source(ctx, *range); !is_nil(source)) {
                        places.sources->insert(get_id(source));
                    }
                }
            }
        }
        if (is_nil(field) || !places.sources->contains(get_id(field))) {
            return std::nullopt;
        }
        auto variable = RangeSourcePlaces::variable_of(field);
        if (std::ranges::find(places.variables, variable) == places.variables.end()) {
            places.variables.push_back(variable);
        }
        return variable;
    }

    // The variable with the place of the bytes that `input = data` reads, if this function has read them
    // from its input
    std::optional<std::string> range_source_place(auto&& ctx, const ebm::SubByteRange& range) {
        const auto source = range_source(ctx, range);
        if (is_nil(source)) {
            return std::nullopt;
        }
        const RangeSourcePlaces& places = ctx.config().range_source_places;
        auto variable = RangeSourcePlaces::variable_of(source);
        if (std::ranges::find(places.variables, variable) == places.variables.end()) {
            return std::nullopt;
        }
        return variable;
    }

    // The path of the error of an encode of a union that holds another case than its condition chooses: the
    // format, as the holder of a union has no name of the .bgn
    ebmgen::expected<std::string> union_error_path(auto&& ctx, const ebm::InitCheck& check) {
        if (auto holder = ctx.template get_field<"member.body.id.field_decl">(check.target_field)) {
            return error_path(ctx, from_weak(holder->parent_struct));
        }
        return std::string();
    }

    constexpr std::string_view union_error_text = "the union holds another case than its condition chooses";

    // Whether the generated code reads a range with a fixed end somewhere
    bool reads_fixed_range(auto&& ctx) {
        for (auto& stmt : ctx.module().module().statements) {
            const auto* range = stmt.body.sub_byte_range();
            if (range && range->stream_type == ebm::StreamType::INPUT && range_end(ctx, *range) == RangeEnd::fixed) {
                return true;
            }
        }
        return false;
    }

    // Whether the generated code reads a range that ends with the whole input somewhere
    bool reads_to_end_of_input(auto&& ctx) {
        for (auto& stmt : ctx.module().module().statements) {
            const auto* range = stmt.body.sub_byte_range();
            if (range && range->stream_type == ebm::StreamType::INPUT && range_end(ctx, *range) == RangeEnd::end_of_input) {
                return true;
            }
        }
        return false;
    }

    // Whether the generated code reads a range at an offset of the whole input somewhere (ADR 0061)
    bool reads_at_offset(auto&& ctx) {
        for (auto& stmt : ctx.module().module().statements) {
            const auto* range = stmt.body.sub_byte_range();
            if (range && range->stream_type == ebm::StreamType::INPUT && range->range_type == ebm::SubByteRangeType::seek_bytes) {
                return true;
            }
        }
        return false;
    }

    // `input = input.subrange(n, off)` is read at `off` of the input. A generator that does not
    // look at the offset would read the bytes of the current position instead.
    // The name of the field that a subrange reads or writes, for a message
    std::string subrange_field_name(auto&& ctx, const ebm::SubByteRange& range) {
        for (auto& stmt : ctx.module().module().statements) {
            const ebm::IOData* io = nullptr;
            if (auto read = stmt.body.read_data()) {
                io = read;
            }
            else if (auto write = stmt.body.write_data()) {
                io = write;
            }
            if (!io || get_id(io->io_ref) != get_id(range.io_ref)) {
                continue;
            }
            if (auto field_name = get_identifier_layer_str(ctx, from_weak(io->field))) {
                return std::string(*field_name);
            }
        }
        return "(unnamed)";
    }

    // --trace: the name in the .bgn of the field that this READ_DATA reads as a whole ("" if it has no name).
    // Nothing for a read of a part of a field or into a temporary.
    std::optional<std::string> trace_field_name(auto&& ctx, const ebm::IOData& read) {
        if (is_nil(read.target)) {
            return std::nullopt;
        }
        auto target = ctx.get(read.target);
        if (!target || target->body.kind != ebm::ExpressionKind::MEMBER_ACCESS) {
            return std::nullopt;
        }
        auto member = ctx.get(*target->body.member());
        if (!member || member->body.kind != ebm::ExpressionKind::IDENTIFIER || get_id(*member->body.id()) != get_id(read.field)) {
            return std::nullopt;
        }
        auto stmt = ctx.get(from_weak(read.field));
        auto decl = stmt ? stmt->body.field_decl() : nullptr;
        if (!decl) {
            return std::nullopt;
        }
        if (is_nil(decl->name)) {
            return std::string();
        }
        auto name = ctx.get(decl->name);
        return name ? std::optional(std::string(name->body.data)) : std::nullopt;
    }

    // --trace: the type as it is written in the .bgn (u16), the name in the generated code for a format
    // and an enum, and [] before the type of the elements for an array
    ebmgen::expected<std::string> trace_type_name(auto&& ctx, ebm::TypeRef ref) {
        MAYBE(type, ctx.get(ref));
        switch (type.body.kind) {
            case ebm::TypeKind::UINT:
                return std::format("u{}", type.body.size()->value());
            case ebm::TypeKind::INT:
                return std::format("i{}", type.body.size()->value());
            case ebm::TypeKind::FLOAT:
                return std::format("f{}", type.body.size()->value());
            case ebm::TypeKind::BOOL:
                return "bool";
            case ebm::TypeKind::ENUM:
            case ebm::TypeKind::STRUCT:
            case ebm::TypeKind::RECURSIVE_STRUCT:
                return std::string(ctx.identifier(from_weak(*type.body.id())));
            case ebm::TypeKind::ARRAY:
            case ebm::TypeKind::VECTOR: {
                MAYBE(element, trace_type_name(ctx, *type.body.element_type()));
                return "[]" + element;
            }
            default:
                return ebmgen::unexpect_error("--trace: a field of the type {} is not supported yet", to_string(type.body.kind));
        }
    }

    // --trace: the name of the field that `x.name` is
    std::string trace_member_name(auto&& ctx, ebm::ExpressionRef expr) {
        if (auto access = ctx.get(expr); access && access->body.member()) {
            if (auto member = ctx.get(*access->body.member()); member && member->body.id()) {
                auto decl = ctx.template get_field<"field_decl">(from_weak(*member->body.id()));
                if (auto name = decl ? ctx.get(decl->name) : nullptr) {
                    return name->body.data;
                }
            }
        }
        return "";
    }

    // Nothing if the size is not fixed
    std::optional<std::uint64_t> trace_type_bits(auto&& ctx, ebm::TypeRef ref) {
        auto type = ctx.get(ref);
        if (!type) {
            return std::nullopt;
        }
        if (auto length = type->body.length(); length && type->body.kind == ebm::TypeKind::ARRAY) {
            auto element = trace_type_bits(ctx, *type->body.element_type());
            return element ? std::optional(*element * length->value()) : std::nullopt;
        }
        if (type->body.kind == ebm::TypeKind::ENUM) {
            return trace_type_bits(ctx, *type->body.base_type());
        }
        if (type->body.kind == ebm::TypeKind::STRUCT) {
            auto decl = ctx.template get_field<"struct_decl">(from_weak(*type->body.id()));
            auto size = decl ? decl->size() : nullptr;
            if (!size || !size->size() || (size->unit != ebm::SizeUnit::BIT_FIXED && size->unit != ebm::SizeUnit::BYTE_FIXED)) {
                return std::nullopt;
            }
            return size->size()->value() * (size->unit == ebm::SizeUnit::BYTE_FIXED ? 8 : 1);
        }
        return type->body.size() ? std::optional<std::uint64_t>(type->body.size()->value()) : std::nullopt;
    }

    // --trace: the bits of a field that is read with nothing traced inside it: an integer, a string of bytes
    // or a format that is a part of a group of bits
    std::optional<std::uint64_t> trace_fixed_bits(auto&& ctx, const ebm::IOData& read) {
        if (read.size.unit == ebm::SizeUnit::BIT_FIXED) {
            return read.size.size()->value();
        }
        if (read.size.unit == ebm::SizeUnit::BYTE_FIXED) {
            return read.size.size()->value() * 8;
        }
        if (read.size.unit == ebm::SizeUnit::ELEMENT_FIXED) {
            return trace_type_bits(ctx, read.data_type);
        }
        return std::nullopt;
    }

    ebmgen::expected<void> check_no_subrange_at_offset(auto&& ctx) {
        for (auto& stmt : ctx.module().module().statements) {
            auto range = stmt.body.sub_byte_range();
            if (!range || range->range_type != ebm::SubByteRangeType::seek_bytes || range->stream_type != ebm::StreamType::INPUT) {
                continue;
            }
            std::string name = "(unnamed)";
            for (auto& read : ctx.module().module().statements) {
                auto io = read.body.read_data();
                if (!io || get_id(io->io_ref) != get_id(range->io_ref)) {
                    continue;
                }
                if (auto field_name = get_identifier_layer_str(ctx, from_weak(io->field))) {
                    name = *field_name;
                    break;
                }
            }
            return ebmgen::unexpect_error("unsupported decode of {}: a subrange with an offset (`input.subrange(length, offset)`) cannot be read yet", name);
        }
        return {};
    }

    // For a generator that has no way yet to pass on the failure of a function (ADR 0057)
    ebmgen::expected<void> check_no_failing_function(auto&& ctx) {
        for (auto& stmt : ctx.module().module().statements) {
            auto fn = stmt.body.func_decl();
            if (!fn || !fn->attribute.can_fail()) {
                continue;
            }
            std::string reason;
            if (auto ref = fn->fail_reason()) {
                MAYBE(text, ctx.get(*ref));
                reason = text.body.data;
            }
            return ebmgen::unexpect_error("fn {} can fail ({}); a function that can fail is not supported for this language yet",
                                          ctx.identifier(stmt.id), reason);
        }
        return {};
    }

    // `// can fail: <reason>` above a function that can fail (ADR 0057)
    void write_fail_reason(auto&& ctx, auto& w) {
        auto ref = ctx.func_decl.fail_reason();
        if (!ref) {
            return;
        }
        auto text = ctx.get(*ref);
        if (!text) {
            return;
        }
        std::string reason = text->body.data;
        auto& prefix = ctx.config().metadata_comment_prefix;
        auto& suffix = ctx.config().metadata_comment_suffix;
        // the reason has text of the .bgn, which must not end the comment
        if (!suffix.empty()) {
            for (auto pos = reason.find(suffix); pos != std::string::npos; pos = reason.find(suffix)) {
                reason.replace(pos, suffix.size(), " ");
            }
        }
        w.writeln(prefix, " can fail: ", reason, suffix.empty() ? "" : " ", suffix);
    }

    ebmgen::expected<std::pair<std::string, std::string>> first_enum_name(auto&& visitor, ebm::TypeRef enum_type) {
        const ebmgen::MappingTable& module_ = get_visitor(visitor).module_;
        MAYBE(type, module_.get_type(enum_type));
        if (auto enum_id = type.body.id()) {
            MAYBE(enum_decl, module_.get_statement(*enum_id));
            if (auto enum_ = enum_decl.body.enum_decl()) {
                return std::make_pair(module_.get_associated_identifier(*enum_id), module_.get_associated_identifier(enum_->members.container[0]));
            }
        }
        return ebmgen::unexpect_error("enum type has no members");
    }

    // Whether every value of an integer expression is an int (-2^31 to 2^31 - 1). Decided by the
    // type, except for a literal, a mask by one (`x & 7`), and the right shift or the widening
    // of such a value.
    bool integer_fits_int(auto&& ctx, ebm::ExpressionRef ref) {
        auto expr = ctx.get(ref);
        if (!expr) {
            return false;
        }
        auto type = ctx.get(expr->body.type);
        if (!type) {
            return false;
        }
        const auto kind = type->body.kind;
        if (auto size = type->body.size()) {
            // The upper half of u32 is no int
            if ((kind == ebm::TypeKind::INT && size->value() <= 32) || (kind == ebm::TypeKind::UINT && size->value() <= 31)) {
                return true;
            }
        }
        if (auto literal = expr->body.int_value()) {
            return literal->value() <= 0x7fffffff;
        }
        if (auto desc = expr->body.type_cast_desc()) {
            // A value that is not negative stays as it is in a type that has room for it
            auto source = ctx.get(desc->source_expr);
            const bool not_negative = ctx.is(ebm::TypeKind::UINT, desc->from_type) || (source && source->body.int_value());
            return not_negative && integer_fits_int(ctx, desc->source_expr);
        }
        if (auto bop = expr->body.bop()) {
            // An int that is not negative
            auto is_small = [&](ebm::ExpressionRef operand) {
                auto operand_expr = ctx.get(operand);
                return operand_expr && !ctx.is(ebm::TypeKind::INT, operand_expr->body.type) && integer_fits_int(ctx, operand);
            };
            if (*bop == ebm::BinaryOp::bit_and) {
                return is_small(*expr->body.left()) || is_small(*expr->body.right());
            }
            if (*bop == ebm::BinaryOp::right_shift) {
                return is_small(*expr->body.left());
            }
        }
        return false;
    }

    // The source of a cast of an integer that may be no int to an enum without a base type
    std::optional<ebm::ExpressionRef> wide_integer_to_enum(auto&& ctx, ebm::TypeRef enum_ref, const ebm::TypeCastDesc& desc) {
        auto enum_type = ctx.get(enum_ref);
        if (desc.cast_kind != ebm::CastType::INT_TO_ENUM || !enum_type || enum_type->body.kind != ebm::TypeKind::ENUM) {
            return std::nullopt;
        }
        if (auto base = enum_type->body.base_type(); base && !is_nil(*base)) {
            return std::nullopt;
        }
        if (integer_fits_int(ctx, desc.source_expr)) {
            return std::nullopt;
        }
        return desc.source_expr;
    }

    // For the languages where an enum without a base type is an int: a wider integer would be
    // cut when it is stored in one.
    ebmgen::expected<void> check_integer_to_enum(auto&& ctx) {
        if (!wide_integer_to_enum(ctx, ctx.type, ctx.type_cast_desc)) {
            return {};
        }
        MAYBE(enum_type, ctx.get(ctx.type));
        std::string name = "(unnamed)";
        if (auto id = enum_type.body.id()) {
            name = ctx.identifier(from_weak(*id));
        }
        return ebmgen::unexpect_error("an integer that may not fit in 32 bits signed is converted to the enum '{}', which has no base type and is an int here; give the enum a base type (`:u64`)", name);
    }

    // An enum without a base type is an int where the language has no wider choice, and the
    // cast of a wider integer to it drops the upper bits: 0x100000001 would equal a member of
    // 1. Compare the integer itself. `cast(is_signed, value)` renders a cast to 64 bits.
    // Gives nothing if no operand is such a cast.
    ebmgen::expected<std::optional<CodeWriter>> compare_wide_integer_as_enum(auto&& ctx, auto&& cast) {
        switch (ctx.bop) {
            case ebm::BinaryOp::equal:
            case ebm::BinaryOp::not_equal:
            case ebm::BinaryOp::less:
            case ebm::BinaryOp::less_or_eq:
            case ebm::BinaryOp::greater:
            case ebm::BinaryOp::greater_or_eq:
                break;
            default:
                return std::nullopt;
        }
        bool is_unsigned = false;
        auto wide_source = [&](ebm::ExpressionRef operand) -> std::optional<ebm::ExpressionRef> {
            auto expr = ctx.get(operand);
            auto desc = expr ? expr->body.type_cast_desc() : nullptr;
            auto source = desc ? wide_integer_to_enum(ctx, expr->body.type, *desc) : std::nullopt;
            is_unsigned = is_unsigned || (source && !ctx.is(ebm::TypeKind::INT, desc->from_type));
            return source;
        };
        const auto left = wide_source(ctx.left);
        const auto right = wide_source(ctx.right);
        if (!left && !right) {
            return std::nullopt;
        }
        MAYBE(left_str, ctx.visit(left ? *left : ctx.left));
        MAYBE(right_str, ctx.visit(right ? *right : ctx.right));
        CodeWriter w;
        w.write("(", cast(!is_unsigned, left_str.to_string()), " ", to_string(ctx.bop), " ", cast(!is_unsigned, right_str.to_string()), ")");
        return w;
    }

    // One side of a comparison of byte sequences.
    struct ByteSequence {
        ebm::ExpressionRef expr;
        std::optional<std::string> literal;   // the bytes of a string literal
        std::optional<std::uint64_t> length;  // nothing for a vector
    };

    struct ByteSequenceComparison {
        bool equal = true;  // `==`; otherwise `!=`
        ByteSequence left;
        ByteSequence right;
    };

    // `==` or `!=` on two byte sequences (arrays, vectors, string literals), for the languages
    // whose own operator does not compare the contents. `other_arrays_are_equality_comparable`:
    // the operator of the language compares the elements of arrays that do not hold bytes; without
    // it such a comparison is an error, because the output would compare references.
    // Gives nothing for any other operation.
    ebmgen::expected<std::optional<ByteSequenceComparison>> byte_sequence_comparison(auto&& ctx, bool other_arrays_are_equality_comparable) {
        if (ctx.bop != ebm::BinaryOp::equal && ctx.bop != ebm::BinaryOp::not_equal) {
            return std::nullopt;
        }
        bool has_array = false;
        bool only_bytes = true;
        auto operand = [&](ebm::ExpressionRef ref) -> ebmgen::expected<ByteSequence> {
            ByteSequence seq{.expr = ref};
            MAYBE(expr, ctx.get(ref));
            auto type_ref = expr.body.type;
            // The peek of a terminator gives `buffer[0]` the type of the buffer, so an
            // element takes its type from the array it is read from.
            if (auto base = expr.body.base(); base && expr.body.kind == ebm::ExpressionKind::INDEX_ACCESS) {
                MAYBE(base_expr, ctx.get(*base));
                MAYBE(base_type, ctx.get(base_expr.body.type));
                if (auto element = base_type.body.element_type()) {
                    type_ref = *element;
                }
            }
            MAYBE(type, ctx.get(type_ref));
            if (type.body.kind != ebm::TypeKind::ARRAY && type.body.kind != ebm::TypeKind::VECTOR) {
                only_bytes = false;
                return seq;
            }
            has_array = true;
            MAYBE(element_type, type.body.element_type());
            only_bytes = only_bytes && is_u8(ctx, element_type);
            if (auto length = type.body.length(); length && type.body.kind == ebm::TypeKind::ARRAY) {
                seq.length = length->value();
            }
            if (auto string_value = expr.body.string_value(); string_value && expr.body.kind == ebm::ExpressionKind::LITERAL_STRING) {
                MAYBE(literal, get_visitor(ctx).module_.get_string_literal(*string_value));
                seq.literal = std::string(literal.body.data);
                seq.length = seq.literal->size();
            }
            return seq;
        };
        MAYBE(left, operand(ctx.left));
        MAYBE(right, operand(ctx.right));
        if (!has_array) {
            return std::nullopt;
        }
        if (!only_bytes) {
            if (other_arrays_are_equality_comparable) {
                return std::nullopt;
            }
            return ebmgen::unexpect_error("unsupported comparison of arrays that are not both byte arrays");
        }
        return ByteSequenceComparison{.equal = ctx.bop == ebm::BinaryOp::equal, .left = std::move(left), .right = std::move(right)};
    }

    // The bytes of a string literal, each as `prefix 0xHH suffix`, joined with ", ".
    inline std::string join_byte_values(std::string_view bytes, std::string_view prefix = "", std::string_view suffix = "") {
        std::string out;
        for (unsigned char c : bytes) {
            if (!out.empty()) {
                out += ", ";
            }
            out += std::format("{}0x{:02x}{}", prefix, c, suffix);
        }
        return out;
    }

    // The inside of a string literal in a language where `\xHH` takes exactly two digits.
    // `also_escaped`: characters that need a `\` besides `"` and `\`.
    inline std::string escape_bytes_as_hex(std::string_view bytes, std::string_view also_escaped = "") {
        std::string out;
        for (unsigned char c : bytes) {
            if (c == '"' || c == '\\' || also_escaped.find(static_cast<char>(c)) != std::string_view::npos) {
                out += '\\';
                out += static_cast<char>(c);
            }
            else if (c >= 0x20 && c < 0x7f) {
                out += static_cast<char>(c);
            }
            else {
                out += std::format("\\x{:02x}", c);
            }
        }
        return out;
    }

    // How to get the value of a cast to iN in a language whose cast only knows the integers it
    // stores a value in.
    struct SignExtension {
        ebm::ExpressionRef source;   // the integer that is cast
        std::uint64_t bits = 0;      // N
        std::uint64_t storage = 64;  // the smallest of 8, 16, 32 and 64 that has N bits
        std::uint64_t shift() const {
            return storage - bits;
        }
    };

    // The value of a cast to iN is the low N bits of the source as two's complement. Whether
    // that has to be computed is decided by the sign and the width M of the source:
    //
    //   source   M < N                      M == N                     M > N
    //   uM       no (u4 -> i12: not         yes (u12 -> i12)           yes (u16 -> i12: the low
    //            negative)                                             12 bits, extended)
    //   iM       no (i4 -> i12: extended    no (the same type)         yes (i16 -> i12)
    //            already)
    //
    // usize counts as u64. An integer literal that iN holds is not extended either. Gives
    // nothing where the answer is no. If N is the width of the storage, a cast of the language
    // does it where that takes the low bits; the caller decides.
    ebmgen::expected<std::optional<SignExtension>> sign_extension_of_cast(auto&& ctx) {
        MAYBE(target, ctx.get(ctx.type));
        if (target.body.kind != ebm::TypeKind::INT) {
            return std::nullopt;
        }
        MAYBE(target_size, target.body.size());
        const std::uint64_t bits = target_size.value();
        auto source_ref = ctx.type_cast_desc.source_expr;
        auto source_type_ref = ctx.type_cast_desc.from_type;
        if (auto call = ctx.type_cast_desc.cast_call()) {
            source_ref = call->id;
            MAYBE(call_expr, ctx.get(call->id));
            source_type_ref = call_expr.body.type;
        }
        MAYBE(source_type, ctx.get(source_type_ref));
        const auto kind = source_type.body.kind;
        if (kind != ebm::TypeKind::INT && kind != ebm::TypeKind::UINT && kind != ebm::TypeKind::USIZE) {
            return std::nullopt;
        }
        std::uint64_t source_bits = 64;
        if (kind != ebm::TypeKind::USIZE) {
            MAYBE(source_size, source_type.body.size());
            source_bits = source_size.value();
        }
        if (source_bits < bits || (source_bits == bits && kind == ebm::TypeKind::INT)) {
            return std::nullopt;
        }
        MAYBE(source, ctx.get(source_ref));
        if (auto literal = source.body.int_value(); literal && bits <= 64 && literal->value() < (std::uint64_t(1) << (bits - 1))) {
            return std::nullopt;
        }
        SignExtension result{.source = source_ref, .bits = bits};
        for (std::uint64_t storage : {8, 16, 32, 64}) {
            if (bits <= storage) {
                result.storage = storage;
                return result;
            }
        }
        return ebmgen::unexpect_error("a cast to a signed integer of {} bits is not supported", bits);
    }

    // A store, with the statements that its value wrote to the writer of the caller (ctx.add_writer())
    // in front of it: `x[i] = input.get()` reads the input first.
    template <class Result>
    ebmgen::expected<Result> after_statements_of_value(auto&& ctx, Result store) {
        MAYBE(got, ctx.get_writer());
        if (got.get().empty()) {
            return store;
        }
        auto w = std::move(got.get());
        w.write(store.to_writer());
        return Result(std::move(w));
    }

    struct IntegerRange {
        __int128 min = 0;
        __int128 max = 0;

        bool contains(const IntegerRange& other) const {
            return min <= other.min && other.max <= max;
        }
    };

    inline IntegerRange range_of_bits(std::uint64_t bits, bool is_signed) {
        if (is_signed) {
            return {.min = -(__int128(1) << (bits - 1)), .max = (__int128(1) << (bits - 1)) - 1};
        }
        return {.min = 0, .max = (__int128(1) << bits) - 1};
    }

    // The values that an expression can have if its operators are not limited to the width of
    // their type, as in Python and Ruby. A field, a variable or the result of a call has a value
    // of its type. Gives nothing for what is not an integer of up to 64 bits.
    std::optional<IntegerRange> integer_range_of(auto&& ctx, ebm::ExpressionRef ref) {
        auto expr = ctx.get(ref);
        auto type = expr ? ctx.get(expr->body.type) : nullptr;
        if (!expr || !type) {
            return std::nullopt;
        }
        std::optional<IntegerRange> of_type;
        const auto size = type->body.size();
        if (type->body.kind == ebm::TypeKind::USIZE) {
            of_type = range_of_bits(64, false);
        }
        else if ((type->body.kind == ebm::TypeKind::INT || type->body.kind == ebm::TypeKind::UINT) && size && size->value() > 0 && size->value() <= 64) {
            of_type = range_of_bits(size->value(), type->body.kind == ebm::TypeKind::INT);
        }
        const auto limited = [](__int128 min, __int128 max) -> std::optional<IntegerRange> {
            constexpr auto limit = __int128(1) << 100;  // far from the limits of __int128
            if (min < -limit || max > limit) {
                return std::nullopt;
            }
            return IntegerRange{.min = min, .max = max};
        };
        switch (expr->body.kind) {
            case ebm::ExpressionKind::LITERAL_INT: {
                const auto value = __int128(expr->body.int_value()->value());
                return IntegerRange{.min = value, .max = value};
            }
            case ebm::ExpressionKind::LITERAL_INT64: {
                const auto value = __int128(*expr->body.int64_value());
                return IntegerRange{.min = value, .max = value};
            }
            case ebm::ExpressionKind::TYPE_CAST: {
                auto source = integer_range_of(ctx, expr->body.type_cast_desc()->source_expr);
                return source && of_type && of_type->contains(*source) ? source : of_type;
            }
            case ebm::ExpressionKind::UNARY_OP: {
                auto operand = integer_range_of(ctx, *expr->body.operand());
                if (!operand) {
                    return std::nullopt;
                }
                switch (*expr->body.uop()) {
                    case ebm::UnaryOp::minus_sign:
                        return limited(-operand->max, -operand->min);
                    case ebm::UnaryOp::bit_not:
                        return limited(-operand->max - 1, -operand->min - 1);
                    default:
                        return std::nullopt;
                }
            }
            case ebm::ExpressionKind::BINARY_OP: {
                const auto left = integer_range_of(ctx, *expr->body.left());
                const auto right = integer_range_of(ctx, *expr->body.right());
                if (!left || !right) {
                    return std::nullopt;
                }
                const bool not_negative = left->min >= 0 && right->min >= 0;
                switch (*expr->body.bop()) {
                    case ebm::BinaryOp::add:
                        return limited(left->min + right->min, left->max + right->max);
                    case ebm::BinaryOp::sub:
                        return limited(left->min - right->max, left->max - right->min);
                    case ebm::BinaryOp::mul: {
                        constexpr auto limit = __int128(1) << 64;
                        if (left->min < -limit || right->min < -limit || left->max > limit || right->max > limit) {
                            return std::nullopt;
                        }
                        const auto products = {left->min / 4 * right->min, left->min / 4 * right->max, left->max / 4 * right->min, left->max / 4 * right->max};
                        if (std::max(products) > (__int128(1) << 97) || std::min(products) < -(__int128(1) << 97)) {
                            return std::nullopt;
                        }
                        const auto exact = {left->min * right->min, left->min * right->max, left->max * right->min, left->max * right->max};
                        return limited(std::min(exact), std::max(exact));
                    }
                    case ebm::BinaryOp::div:
                        return not_negative ? std::optional(IntegerRange{.min = 0, .max = left->max}) : std::nullopt;
                    case ebm::BinaryOp::mod:
                        return not_negative ? std::optional(IntegerRange{.min = 0, .max = std::min(left->max, right->max)}) : std::nullopt;
                    case ebm::BinaryOp::left_shift:
                        if (!not_negative || right->max >= 64 || left->max > (__int128(1) << 64)) {
                            return std::nullopt;
                        }
                        return left->max > ((__int128(1) << 100) >> int(right->max)) ? std::nullopt : limited(left->min << int(right->min), left->max << int(right->max));
                    case ebm::BinaryOp::right_shift:
                        if (!not_negative) {
                            return left;
                        }
                        return IntegerRange{.min = 0, .max = right->min >= 100 ? 0 : left->max >> int(right->min)};
                    case ebm::BinaryOp::bit_and:
                        if (left->min < 0 && right->min < 0) {
                            return std::nullopt;
                        }
                        return IntegerRange{.min = 0, .max = left->min < 0 ? right->max : (right->min < 0 ? left->max : std::min(left->max, right->max))};
                    case ebm::BinaryOp::bit_or:
                    case ebm::BinaryOp::bit_xor: {
                        if (!not_negative) {
                            return std::nullopt;
                        }
                        __int128 all_bits = 0;
                        while (all_bits < std::max(left->max, right->max)) {
                            all_bits = all_bits * 2 + 1;
                        }
                        return IntegerRange{.min = 0, .max = all_bits};
                    }
                    default:
                        return std::nullopt;
                }
            }
            default:
                return of_type;
        }
    }

    // The parameter of the setter of a union field or of a vector, or its length. The setter
    // casts it, not the user: a value that does not fit must not become another one.
    bool is_value_given_to_setter(auto&& ctx, ebm::ExpressionRef ref) {
        if (auto array = ctx.template get_field<"array_expr">(ref)) {
            ref = *array;
        }
        auto param = ctx.template get_field<"body.id.param_decl">(ref);
        auto function = param ? ctx.template get_field<"func_decl">(ebm::StatementRef(param->related_function.id)) : nullptr;
        return function && (function->kind == ebm::FunctionKind::PROPERTY_SETTER || function->kind == ebm::FunctionKind::VECTOR_SETTER);
    }

    // Whether the value of the cast can be outside of the integer type it is cast to.
    bool cast_can_lose_bits(auto&& ctx, ebm::TypeRef target_ref, ebm::ExpressionRef source) {
        if (is_value_given_to_setter(ctx, source)) {
            return false;
        }
        auto target = ctx.get(target_ref);
        const auto size = target ? target->body.size() : nullptr;
        if (!size || size->value() == 0 || size->value() > 64 || (target->body.kind != ebm::TypeKind::INT && target->body.kind != ebm::TypeKind::UINT)) {
            return false;
        }
        auto expr = ctx.get(source);
        const auto kind = expr ? ctx.get_kind(expr->body.type) : std::nullopt;
        if (kind != ebm::TypeKind::INT && kind != ebm::TypeKind::UINT && kind != ebm::TypeKind::USIZE) {
            return false;
        }
        // What an operator does with a value outside of its own type is not a matter of this cast
        const bool to_signed = target->body.kind == ebm::TypeKind::INT;
        const auto source_type = ctx.get(expr->body.type);
        const auto source_size = source_type->body.size();
        const auto source_bits = kind == ebm::TypeKind::USIZE || !source_size ? 64 : source_size->value();
        const bool from_signed = kind == ebm::TypeKind::INT;
        const bool sign_changes = to_signed ? !from_signed && size->value() == source_bits : from_signed;
        if (size->value() >= source_bits && !sign_changes) {
            return false;
        }
        const auto range = integer_range_of(ctx, source);
        return !range || !range_of_bits(size->value(), to_signed).contains(*range);
    }

    // The value of a constant expression of integers. Gives nothing if it is not one.
    std::optional<__int128> constant_value_of(auto&& ctx, ebm::ExpressionRef ref) {
        auto expr = ctx.get(ref);
        if (!expr) {
            return std::nullopt;
        }
        if (auto id = expr->body.id()) {
            // `B = A` in an enum, or a constant defined elsewhere
            if (auto member = ctx.template get_field<"enum_member_decl">(*id)) {
                return !is_nil(member->value) ? constant_value_of(ctx, member->value) : std::nullopt;
            }
            auto var = ctx.template get_field<"var_decl">(*id);
            return var && var->decl_kind() == ebm::VariableDeclKind::CONSTANT && !is_nil(var->initial_value) ? constant_value_of(ctx, var->initial_value) : std::nullopt;
        }
        if (auto cast = expr->body.type_cast_desc()) {
            const auto value = constant_value_of(ctx, cast->source_expr);
            const auto range = integer_range_of(ctx, ref);
            return value && range && range->contains({.min = *value, .max = *value}) ? value : std::nullopt;
        }
        if (auto bop = expr->body.bop()) {
            const auto left = constant_value_of(ctx, *expr->body.left());
            const auto right = constant_value_of(ctx, *expr->body.right());
            if (!left || !right) {
                return std::nullopt;
            }
            if (*left >= 0 && *right >= 0) {
                switch (*bop) {
                    case ebm::BinaryOp::bit_and:
                        return *left & *right;
                    case ebm::BinaryOp::bit_or:
                        return *left | *right;
                    case ebm::BinaryOp::bit_xor:
                        return *left ^ *right;
                    case ebm::BinaryOp::right_shift:
                        return *right < 100 ? *left >> int(*right) : 0;
                    case ebm::BinaryOp::div:
                        return *right != 0 ? std::optional(*left / *right) : std::nullopt;
                    case ebm::BinaryOp::mod:
                        return *right != 0 ? std::optional(*left % *right) : std::nullopt;
                    default:
                        break;
                }
            }
        }
        // the operators that keep a single value a single value in integer_range_of
        const auto range = integer_range_of(ctx, ref);
        return range && range->min == range->max ? std::optional(range->min) : std::nullopt;
    }

    // The members of an enum that have the value of an earlier one, with that one. The value has the
    // name that was written first; many languages refuse a second case, or a second member, for it.
    std::unordered_map<std::uint64_t, ebm::StatementRef> enum_members_of_same_value(auto&& ctx, const ebm::EnumDecl& decl) {
        std::unordered_map<std::uint64_t, ebm::StatementRef> result;
        std::vector<std::pair<__int128, ebm::StatementRef>> first;
        for (auto& member_ref : decl.members.container) {
            auto member = ctx.template get_field<"enum_member_decl">(member_ref);
            if (!member || is_nil(member->value)) {
                continue;
            }
            const auto value = constant_value_of(ctx, member->value);
            if (!value) {
                continue;
            }
            auto found = std::ranges::find(first, *value, [](auto& f) { return f.first; });
            if (found != first.end()) {
                result.emplace(get_id(member_ref), found->second);
            }
            else {
                first.emplace_back(*value, member_ref);
            }
        }
        return result;
    }

    // The low bits of a cast like u4(x), which a cast to the integer that stores it does not take
    std::optional<std::uint64_t> mask_of_cast(auto&& ctx) {
        auto target = ctx.get(ctx.type);
        const auto size = target ? target->body.size() : nullptr;
        if (!size || target->body.kind != ebm::TypeKind::UINT || size->value() == 0 || size->value() >= 64 ||
            size->value() == 8 || size->value() == 16 || size->value() == 32) {
            return std::nullopt;
        }
        auto call = ctx.type_cast_desc.cast_call();
        if (!cast_can_lose_bits(ctx, ctx.type, call ? call->id : ctx.type_cast_desc.source_expr)) {
            return std::nullopt;
        }
        return ~std::uint64_t(0) >> (64 - size->value());
    }

    // The mask of mask_of_cast does not fit in the signed type that stores the source (u15(x) with x i7:
    // 32767 is not an int8), so the source must be converted to the target before it is masked.
    bool is_mask_after_cast(auto&& ctx, std::uint64_t mask) {
        auto source_type = ctx.get(ctx.type_cast_desc.from_type);
        const auto size = source_type ? source_type->body.size() : nullptr;
        if (!size || source_type->body.kind != ebm::TypeKind::INT || size->value() == 0 || size->value() > 64) {
            return false;
        }
        const auto storage = std::bit_ceil(std::max<std::uint64_t>(size->value(), 8));
        return mask > (~std::uint64_t(0) >> (65 - storage));
    }

    // A cast to an integer in a language whose integers have no width: `u8(x)` is the low 8 bits
    // of x, and for a signed type the sign bit gets its weight. Gives nothing where the value
    // is one of the type already. render gives the text of an expression.
    ebmgen::expected<std::optional<std::string>> low_bits_of_cast(auto&& ctx, auto&& render) {
        MAYBE(extension, sign_extension_of_cast(ctx));
        MAYBE(target, ctx.get(ctx.type));
        auto source = ctx.type_cast_desc.source_expr;
        if (auto call = ctx.type_cast_desc.cast_call()) {
            source = call->id;
        }
        const bool is_setter = is_value_given_to_setter(ctx, source);
        const auto size = target.body.size();
        const bool from_signed = target.body.kind == ebm::TypeKind::UINT && size && size->value() <= 64 && ctx.is(ebm::TypeKind::INT, ctx.type_cast_desc.from_type);
        if (is_setter ? !extension && !from_signed : !cast_can_lose_bits(ctx, ctx.type, source)) {
            return std::nullopt;
        }
        MAYBE(text, render(source));
        const std::uint64_t mask = ~std::uint64_t(0) >> (64 - size->value());
        if (target.body.kind == ebm::TypeKind::UINT) {
            return std::format("({} & 0x{:x})", text.to_string(), mask);
        }
        const std::uint64_t sign = std::uint64_t(1) << (size->value() - 1);
        return std::format("((({} & 0x{:x}) ^ 0x{:x}) - 0x{:x})", text.to_string(), mask, sign, sign);
    }

    // A cast from an enum to an integer that does not hold every value of the base type of the enum
    // (an enum of u8 to i8). Gives the bits of the target and whether it is signed, for a language
    // whose integers have no width, where the value of the enum is a number of its base type.
    struct EnumCastBits {
        std::uint64_t bits = 0;
        bool is_signed = false;
        std::uint64_t mask() const {
            return ~std::uint64_t(0) >> (64 - bits);
        }
        std::uint64_t sign() const {
            return std::uint64_t(1) << (bits - 1);
        }
    };
    ebmgen::expected<std::optional<EnumCastBits>> enum_cast_bits(auto&& ctx) {
        if (ctx.type_cast_desc.cast_kind != ebm::CastType::ENUM_TO_INT) {
            return std::nullopt;
        }
        MAYBE(target, ctx.get(ctx.type));
        const auto size = target.body.size();
        if (!size || size->value() == 0 || size->value() > 64 || (target.body.kind != ebm::TypeKind::INT && target.body.kind != ebm::TypeKind::UINT)) {
            return std::nullopt;
        }
        MAYBE(from, ctx.get(ctx.type_cast_desc.from_type));
        auto id = from.body.id();
        auto decl = id ? ctx.template get_field<"enum_decl">(from_weak(*id)) : nullptr;
        if (!decl || is_nil(decl->base_type)) {
            return std::nullopt;
        }
        MAYBE(base, ctx.get(decl->base_type));
        const auto base_size = base.body.size();
        if (!base_size || (base.body.kind != ebm::TypeKind::INT && base.body.kind != ebm::TypeKind::UINT)) {
            return std::nullopt;
        }
        const bool to_signed = target.body.kind == ebm::TypeKind::INT;
        const bool from_signed = base.body.kind == ebm::TypeKind::INT;
        const auto bits = size->value();
        const auto base_bits = base_size->value();
        const bool holds = (to_signed == from_signed && bits >= base_bits) || (!from_signed && to_signed && bits > base_bits);
        if (holds) {
            return std::nullopt;
        }
        return EnumCastBits{.bits = bits, .is_signed = to_signed};
    }

    struct FloatBits {
        bool to_float = false;   // from the integer to the float, or the other way
        std::uint64_t bits = 0;  // 16, 32 or 64
    };

    // The cast (of a TYPE_CAST context) if it is the one between a float and its bits: the IO of a
    // floating point field, f32.from_bits(x) or f.to_bits() (ADR 0058).
    // Most of the languages have no type for f16 and keep the value in a wider float, so 16 bits
    // need a conversion and not only the same bits as another type (see has_f16).
    ebmgen::expected<std::optional<FloatBits>> float_field_bits(auto&& ctx, ebm::TypeRef target_type, const ebm::TypeCastDesc& cast) {
        const bool to_float = cast.cast_kind == ebm::CastType::INT_TO_FLOAT_BIT;
        if (!to_float && cast.cast_kind != ebm::CastType::FLOAT_TO_INT_BIT) {
            return std::nullopt;
        }
        MAYBE(target, ctx.get(target_type));
        MAYBE(source, ctx.get(cast.from_type));
        MAYBE(target_size, target.body.size());
        MAYBE(source_size, source.body.size());
        const std::uint64_t bits = target_size.value();
        if (const auto width = to_float ? bits : source_size.value(); width != 16 && width != 32 && width != 64) {
            return ebmgen::unexpect_error("a float of {} bits is not supported; use f16, f32 or f64", width);
        }
        if (bits != source_size.value() || (bits != 16 && bits != 32 && bits != 64)) {
            return ebmgen::unexpect_error("the bits of a float of {} bits cannot be an integer of {} bits", to_float ? bits : source_size.value(), to_float ? source_size.value() : bits);
        }
        return FloatBits{.to_float = to_float, .bits = bits};
    }

    ebmgen::expected<std::optional<FloatBits>> float_field_bits(auto&& ctx) {
        return float_field_bits(ctx, ctx.type, ctx.type_cast_desc);
    }

    // The constant that an INT_TO_FLOAT_BIT cast gives, as a decimal literal of a 64 bit float
    // (`1.5`, `3.4028235677973366e+38`); nothing if it is not a constant, or one without such a
    // literal (infinity, NaN, -0).
    // `suffix` is what the language adds to such a literal, `float_suffix` to one of up to 32 bits.
    ebmgen::expected<std::optional<std::string>> float_literal(auto&& ctx, const ebm::TypeCastDesc& cast, std::uint64_t width, std::string_view float_suffix = "", std::string_view suffix = "") {
        if (cast.cast_kind != ebm::CastType::INT_TO_FLOAT_BIT) {
            return std::nullopt;
        }
        MAYBE(source, ctx.get(cast.source_expr));
        std::uint64_t bits = 0;
        if (auto small = source.body.int_value(); small && source.body.kind == ebm::ExpressionKind::LITERAL_INT) {
            bits = small->value();
        }
        else if (auto large = source.body.int64_value(); large && source.body.kind == ebm::ExpressionKind::LITERAL_INT64) {
            bits = *large;
        }
        else {
            return std::nullopt;
        }
        double value = 0;
        if (width == 64) {
            value = std::bit_cast<double>(bits);
        }
        else if (width == 32) {
            value = std::bit_cast<float>(std::uint32_t(bits));
        }
        else if ((bits >> 10 & 0x1f) == 0x1f) {
            return std::nullopt;
        }
        else {
            const int exponent = bits >> 10 & 0x1f;
            const auto fraction = double(bits & 0x3ff);
            value = exponent == 0 ? std::ldexp(fraction, -24) : std::ldexp(1024 + fraction, exponent - 25);
            value = bits >> 15 & 1 ? -value : value;
        }
        if (!std::isfinite(value) || (value == 0 && std::signbit(value))) {
            return std::nullopt;
        }
        auto text = std::format("{}", value);
        if (text.find_first_of(".e") == std::string::npos) {
            text += ".0";
        }
        text += width <= 32 ? float_suffix : suffix;
        return value < 0 ? "(" + text + ")" : text;
    }

    ebmgen::expected<std::optional<std::string>> float_literal(auto&& ctx, std::string_view float_suffix = "", std::string_view suffix = "") {
        MAYBE(type, ctx.get(ctx.type));
        auto size = type.body.size();
        return size ? float_literal(ctx, ctx.type_cast_desc, size->value(), float_suffix, suffix) : std::nullopt;
    }

    // whether the module has a cast of this kind between a float of `bits` and an integer
    // (`integer_bits`: the width of the unsigned integer; 0 for any)
    bool has_float_cast(auto&& ctx, ebm::CastType kind, std::uint64_t bits, std::uint64_t integer_bits = 0) {
        const bool to_float = kind == ebm::CastType::INT_TO_FLOAT || kind == ebm::CastType::INT_TO_FLOAT_BIT;
        for (auto& expr : ctx.module().module().expressions) {
            auto cast = expr.body.type_cast_desc();
            if (!cast || cast->cast_kind != kind) {
                continue;
            }
            auto floating = ctx.get(to_float ? expr.body.type : cast->from_type);
            auto integer = ctx.get(to_float ? cast->from_type : expr.body.type);
            if (!floating || !integer || !floating->body.size() || (bits != 0 && floating->body.size()->value() != bits)) {
                continue;
            }
            const auto width = integer->body.size() ? integer->body.size()->value() : 64;
            if (integer_bits == 0 || (width == integer_bits && integer->body.kind != ebm::TypeKind::INT)) {
                return true;
            }
        }
        return false;
    }

    // whether the module needs the functions that convert between an f16 and its bits
    bool has_f16(auto&& ctx) {
        for (auto& type : ctx.module().module().types) {
            if (type.body.kind == ebm::TypeKind::FLOAT && type.body.size() && type.body.size()->value() == 16) {
                return true;
            }
        }
        return false;
    }

    void modify_keyword_identifier(ebm::ExtendedBinaryModule& m, const std::unordered_set<std::string_view>& keyword_list, auto&& change_rule) {
        for (auto& ident : m.identifiers) {
            if (keyword_list.contains(ident.body.data)) {
                ident.body.data = change_rule(ident.body.data);
            }
        }
    }

    // The same, and the errors keep to the names of the .bgn (error_path)
    void modify_keyword_identifier(auto&& ctx, const std::unordered_set<std::string_view>& keyword_list, auto&& change_rule)
        requires requires { ctx.config().names_of_source; }
    {
        for (const auto& ident : ctx.ebm.identifiers) {
            if (keyword_list.contains(ident.body.data)) {
                ctx.config().names_of_source.emplace(get_id(ident.id), ident.body.data);
            }
        }
        modify_keyword_identifier(ctx.ebm, keyword_list, change_rule);
    }

    // The fields of the unions whose case a getter asks for (HOLDS_ALTERNATIVE, ADR 0089): a state
    // chooses their case, and the getter is not given the state. A language whose union does not
    // tell which case it holds keeps a tag for these unions only.
    inline std::unordered_set<std::uint64_t> unions_asked_which_case(auto&& visitor) {
        ebmgen::MappingTable& module_ = get_visitor(visitor).module_;
        std::unordered_set<std::uint64_t> fields;
        for (auto& expr : module_.module().expressions) {
            auto target = expr.body.target_expr();
            if (expr.body.kind != ebm::ExpressionKind::HOLDS_ALTERNATIVE || !target) {
                continue;
            }
            auto target_expr = module_.get_expression(*target);
            auto member = target_expr ? target_expr->body.member() : nullptr;
            auto member_expr = member ? module_.get_expression(*member) : nullptr;
            auto id = member_expr ? member_expr->body.id() : nullptr;
            if (id) {
                fields.insert(get_id(*id));
            }
        }
        return fields;
    }

    ebmgen::expected<size_t> get_struct_union_index(auto&& visitor, ebm::TypeRef variant_type, ebm::TypeRef candidate_type) {
        ebmgen::MappingTable& module_ = get_visitor(visitor).module_;
        MAYBE(type, module_.get_type(variant_type));
        if (type.body.kind != ebm::TypeKind::STRUCT_UNION) {
            return ebmgen::unexpect_error("not STRUCT_UNION variant type");
        }
        MAYBE(desc, type.body.struct_union_desc());
        for (size_t i = 0; i < desc.variant_desc.members.container.size(); ++i) {
            if (get_id(desc.variant_desc.members.container[i]) == get_id(candidate_type)) {
                return i;
            }
        }
        return ebmgen::unexpect_error("type not found in variant members");
    }

    ebmgen::expected<ebm::TypeRef> get_struct_union_member_from_field(auto&& visitor, ebm::StatementRef field_ref) {
        ebmgen::MappingTable& module_ = get_visitor(visitor).module_;
        MAYBE(field_stmt, module_.get_statement(field_ref));
        ebm::WeakStatementRef parent_struct_ref;
        if (auto field_decl = field_stmt.body.field_decl()) {
            parent_struct_ref = field_decl->parent_struct;
        }
        else if (auto prop_decl = field_stmt.body.property_decl()) {
            parent_struct_ref = prop_decl->parent_format;
        }
        else {
            return ebmgen::unexpect_error("not field or property");
        }
        MAYBE(parent_struct, module_.get_statement(parent_struct_ref));
        MAYBE(struct_decl, parent_struct.body.struct_decl());
        MAYBE(rel_var, struct_decl.related_variant());
        MAYBE(type, module_.get_type(rel_var));
        if (type.body.kind != ebm::TypeKind::STRUCT_UNION) {
            return ebmgen::unexpect_error("not STRUCT_UNION variant type");
        }
        MAYBE(desc, type.body.struct_union_desc());
        for (auto& member_type_ref : desc.variant_desc.members.container) {
            MAYBE(member_type, module_.get_type(member_type_ref));
            MAYBE(member_stmt_id, member_type.body.id());
            if (get_id(member_stmt_id) == get_id(parent_struct_ref)) {
                return member_type_ref;
            }
        }
        return ebmgen::unexpect_error("type not found in variant members");
    }

    ebmgen::expected<ebm::StatementRef> parent_struct_to_parent_format(auto&& visitor, ebm::StatementRef struct_ref) {
        ebmgen::MappingTable& module_ = get_visitor(visitor).module_;
        MAYBE(struct_stmt, module_.get_statement(struct_ref));
        auto p = struct_stmt.body.struct_decl();
        ebm::StatementRef stmt_ref = struct_ref;
        while (p) {
            auto rel = p->related_variant();
            if (!rel) {
                return stmt_ref;
            }
            MAYBE(variant_type, module_.get_type(*rel));
            MAYBE(variant_desc, variant_type.body.struct_union_desc());
            MAYBE(parent_field_stmt, module_.get_statement(variant_desc.related_field));
            MAYBE(field_decl, parent_field_stmt.body.field_decl());
            stmt_ref = from_weak(field_decl.parent_struct);
            MAYBE(parent_struct_stmt, module_.get_statement(stmt_ref));
            p = parent_struct_stmt.body.struct_decl();
        }
        return ebmgen::unexpect_error("cannot find parent format");
    }

    // Register an identifier modifier that suffixes reserved words:
    // `if (is_reserved(name)) name += suffix;`. The reserved-word set stays
    // with the language (ebm2cpp keywords, ebm2wuffs keywords+primitives);
    // only the suffix strategy is shared. Languages that escape instead of
    // suffixing (ebm2zig's @"...") keep their own modifier.
    void suffix_reserved_identifiers(auto&& ctx, auto is_reserved, std::string suffix = "_") {
        ctx.module().set_identifier_modifier(
            [is_reserved = std::move(is_reserved), suffix = std::move(suffix)](ebm::StatementRef, std::string& name) {
                if (is_reserved(name)) {
                    name += suffix;
                }
            });
    }

    struct ByteArrayLiteral {
        size_t length = 0;  // declared ARRAY length (element count)
        std::string bytes;  // raw string-literal bytes
    };

    // Detect `const <name>: [u8; N] = "string-literal"`: a fixed-length UINT8
    // array variable initialized from a LITERAL_STRING. Languages whose string
    // literals don't type-check as byte arrays (rust &str, cpp const char[])
    // emit a bytes-array literal instead via config().byte_array_literal_wrapper.
    ebmgen::expected<std::optional<ByteArrayLiteral>> detect_byte_array_literal(auto&& vctx) {
        if (is_nil(vctx.var_decl.initial_value)) {
            return std::nullopt;
        }
        MAYBE(var_type, vctx.get(vctx.var_decl.var_type));
        if (var_type.body.kind != ebm::TypeKind::ARRAY) {
            return std::nullopt;
        }
        auto element_type_p = var_type.body.element_type();
        auto length_p = var_type.body.length();
        if (!element_type_p || !length_p) {
            return std::nullopt;
        }
        MAYBE(element_type, vctx.get(*element_type_p));
        if (element_type.body.kind != ebm::TypeKind::UINT) {
            return std::nullopt;
        }
        auto size_p = element_type.body.size();
        if (!size_p || size_p->value() != 8) {
            return std::nullopt;
        }
        MAYBE(init_expr, vctx.get(vctx.var_decl.initial_value));
        if (init_expr.body.kind != ebm::ExpressionKind::LITERAL_STRING) {
            return std::nullopt;
        }
        auto string_value_p = init_expr.body.string_value();
        if (!string_value_p) {
            return std::nullopt;
        }
        MAYBE(str_lit, vctx.module().get_string_literal(*string_value_p));
        return std::optional(ByteArrayLiteral{static_cast<size_t>(length_p->value()), std::string(str_lit.body.data)});
    }

    // Line-1 banner for generated output files:
    // `<prefix> Code generated by <tool> at <repo_url>, DO NOT EDIT.<suffix>`
    // The tool name comes from the visitor's program_name. Comment syntax is
    // passed explicitly (not metadata_comment_prefix) because several backends
    // use a different comment style for the banner than for metadata comments.
    template <class CodeWriter>
    void write_generated_banner(auto&& ctx, CodeWriter& w, std::string_view comment_prefix = "//", std::string_view comment_suffix = "") {
        w.writeln(comment_prefix, " Code generated by ", get_visitor(ctx).program_name, " at ", repo_url, ", DO NOT EDIT.", comment_suffix);
    }

    struct FuncParamNames {
        std::vector<std::string> params;        // all parameter identifiers, in declaration order
        std::vector<std::string> state_params;  // subset of params with is_state_variable()
        std::string args;                       // params joined with ", "
        std::string state_args;                 // state_params joined with ", "
    };

    ebmgen::expected<FuncParamNames> collect_func_param_names(auto&& visitor, const ebm::FunctionDecl& func) {
        ebmgen::MappingTable& module_ = get_visitor(visitor).module_;
        FuncParamNames names;
        for (auto& param : func.params.container) {
            auto param_name = module_.get_associated_identifier(param);
            if (!names.args.empty()) {
                names.args += ", ";
            }
            names.args += param_name;
            names.params.push_back(param_name);
            MAYBE(param_stmt, module_.get_statement(param));
            if (auto pd = param_stmt.body.param_decl(); pd && pd->is_state_variable()) {
                if (!names.state_args.empty()) {
                    names.state_args += ", ";
                }
                names.state_args += param_name;
                names.state_params.push_back(param_name);
            }
        }
        return names;
    }

    // The function that a public decode or encode of a format (bytes in, an object out, and back)
    // calls: the wrapper that gives the state variables their first values, if there is one, and
    // the parameters after its reader or writer (the state variables).
    struct PublicCodecEntry {
        std::string_view name;  // of the public one: decode, encode or encode_without_checks
        ebm::StatementRef fn;
        std::vector<ebm::StatementRef> extra_params;
    };

    struct PublicCodecEntries {
        std::optional<PublicCodecEntry> decode;
        // encode, and encode_without_checks with the option of ebmgen (ADR 0087)
        std::vector<PublicCodecEntry> encodes;
    };

    // For a language that writes the names of its own in another way: encodeWithoutChecks. Once, before any
    // name is asked for.
    void name_encode_without_checks(auto&& ctx, std::string name) {
        auto& current = ctx.config().without_checks_name;
        for (auto& ident : ctx.ebm.identifiers) {
            // also encode_without_checks_impl and the like
            if (ident.body.data.starts_with(current)) {
                ident.body.data.replace(0, current.size(), name);
            }
        }
        current = std::move(name);
    }

    // Is it made by ebmgen --encode-without-checks (ADR 0087): also the one that writes at a bit offset (ADR 0046)
    bool is_any_encode_without_checks(auto&& ctx, const ebm::FunctionDecl& func) {
        if (func.kind != ebm::FunctionKind::ENCODE) {
            return false;
        }
        auto name = ctx.module().get_identifier(func.name);
        return name && name->body.data.starts_with(ctx.config().without_checks_name);
    }

    // Is it the encode that ebmgen --encode-without-checks adds, or the one under its wrapper
    bool is_encode_without_checks(auto&& ctx, const ebm::FunctionDecl& func) {
        return !func.attribute.is_very_slow() && is_any_encode_without_checks(ctx, func);
    }

    // The one of a struct (the one under its wrapper, if there is a wrapper), or nullptr
    const ebm::StatementRef* encode_without_checks_of(auto&& ctx, const ebm::StructDecl& decl) {
        if (auto methods = decl.methods()) {
            for (auto& ref : methods->container) {
                auto func = ctx.template get_field<"func_decl">(ref);
                if (func && is_encode_without_checks(ctx, *func)) {
                    return &ref;
                }
            }
        }
        return nullptr;
    }

    // The public decode and encode of the format of a STRUCT_DECL (ctx), each if the format has
    // one. A member of a union field (has_related_variant) is left to the caller.
    ebmgen::expected<PublicCodecEntries> public_codec_entries(auto&& ctx) {
        PublicCodecEntries entries;
        auto entry_of = [&](std::string_view name, const ebm::StatementRef* fn_) -> ebmgen::expected<std::optional<PublicCodecEntry>> {
            if (!fn_ || is_nil(*fn_)) {
                return std::nullopt;
            }
            auto fn = fn_;
            MAYBE(impl, ctx.template get_field<"func_decl">(*fn));
            if (auto wrapper = impl.wrapper_function(); wrapper && !is_nil(*wrapper)) {
                fn = wrapper;
            }
            MAYBE(decl, ctx.template get_field<"func_decl">(*fn));
            PublicCodecEntry entry{.name = name, .fn = *fn};
            bool first = true;
            for (auto& p : decl.params.container) {
                if (first) {
                    first = false;
                    continue;
                }
                entry.extra_params.push_back(p);
            }
            return entry;
        };
        MAYBE(decode, entry_of("decode", ctx.struct_decl.decode_fn()));
        entries.decode = std::move(decode);
        MAYBE(encode, entry_of("encode", ctx.struct_decl.encode_fn()));
        MAYBE(without_checks, entry_of(ctx.config().without_checks_name, encode_without_checks_of(ctx, ctx.struct_decl)));
        for (auto entry : {&encode, &without_checks}) {
            if (*entry) {
                entries.encodes.push_back(std::move(**entry));
            }
        }
        return entries;
    }

    // The extra parameters of a PublicCodecEntry as written by the language (", a: T, b: U") and
    // as the arguments of the call (", a, b")
    ebmgen::expected<std::pair<std::string, std::string>> public_codec_extra_params(auto&& ctx, const PublicCodecEntry& entry) {
        std::string params, args;
        for (auto& p : entry.extra_params) {
            MAYBE(param, ctx.visit(p));
            params += ", " + param.to_string();
            args += ", " + std::string(ctx.identifier(p));
        }
        return std::make_pair(params, args);
    }

    // parent_struct != parent_format: the property lives on an anon inner
    // variant-arm struct while its accessor is emitted onto the outer format
    // (see collect_anon_inner_descendants / emit_anon_inner_properties).
    inline bool is_inner_anon_property(const ebm::PropertyDecl& prop) {
        return get_id(prop.parent_struct) != get_id(prop.parent_format);
    }

    struct PropertyAccessInfo {
        ebm::StatementRef member_stmt;              // the PROPERTY_DECL statement the member expression refers to
        const ebm::PropertyDecl* prop = nullptr;
        ebm::StatementRef getter_ref;               // nil when the property has no getter function
        const ebm::FunctionDecl* getter = nullptr;  // null when getter_ref is nil
        ebm::MergeMode merge_mode{};
        bool inner_anon = false;          // is_inner_anon_property: the accessor is hoisted onto
                                          // parent_format with a `<parent_struct_ident><sep><member_ident>` name
        std::string member_ident;         // identifier of the member expression
        std::string parent_struct_ident;  // identifier of prop->parent_struct
        std::string parent_format_ident;  // identifier of prop->parent_format
        FuncParamNames getter_params;     // empty when getter is null

        // Accessor method name after hoisting onto parent_format:
        // <parent_struct_ident><sep><member_ident>. Definition-side
        // counterpart: hoisted_accessor_inner_ident. Pass sep="" for
        // backends whose identifiers join without separator.
        std::string hoisted_method_name(std::string_view sep = "_") const {
            return parent_struct_ident + std::string(sep) + member_ident;
        }
    };

    // Resolve the member of a MEMBER_ACCESS expression to a property-getter call shape.
    // Returns std::nullopt when the member statement is not a PROPERTY_DECL, so callers
    // can fall through to their other branches or the default `base.member` emission.
    // With require_getter=true (default) a PROPERTY_DECL without getter function is an
    // error; pass false for generators that fall back to default emission in that case.
    ebmgen::expected<std::optional<PropertyAccessInfo>> analyze_property_member_access(auto&& visitor, ebm::ExpressionRef member, bool require_getter = true) {
        ebmgen::MappingTable& module_ = get_visitor(visitor).module_;
        MAYBE(member_expr, module_.get_expression(member));
        MAYBE(id, member_expr.body.id());
        MAYBE(member_stmt, module_.get_statement(from_weak(id)));
        if (member_stmt.body.kind != ebm::StatementKind::PROPERTY_DECL) {
            return std::nullopt;
        }
        MAYBE(prop, member_stmt.body.property_decl());
        PropertyAccessInfo info;
        info.member_stmt = from_weak(id);
        info.prop = &prop;
        info.merge_mode = prop.merge_mode;
        info.inner_anon = is_inner_anon_property(prop);
        MAYBE(member_ident, module_.get_associated_identifier(member));
        info.member_ident = member_ident;
        info.parent_struct_ident = module_.get_associated_identifier(prop.parent_struct);
        info.parent_format_ident = module_.get_associated_identifier(prop.parent_format);
        if (is_nil(prop.getter_function.id)) {
            if (require_getter) {
                return ebmgen::unexpect_error("PROPERTY_DECL member access without getter function");
            }
            return std::optional(std::move(info));
        }
        info.getter_ref = prop.getter_function.id;
        MAYBE(getter_stmt, module_.get_statement(info.getter_ref));
        MAYBE(getter_decl, getter_stmt.body.func_decl());
        info.getter = &getter_decl;
        MAYBE(getter_params, collect_func_param_names(visitor, getter_decl));
        info.getter_params = std::move(getter_params);
        return std::optional(std::move(info));
    }

    // Definition-side counterpart of PropertyAccessInfo::hoisted_method_name:
    // when fctx's FUNCTION_DECL is a property accessor hoisted out of an anon
    // inner variant-arm struct (its PropertyDecl's parent_struct differs from
    // the function's parent_format), return the inner struct identifier the
    // emitted method name must be prefixed with; nullopt otherwise.
    // Composition with other prefixes (set_, separators) stays with each backend.
    std::optional<std::string> hoisted_accessor_inner_ident(auto&& fctx) {
        if (auto prop_ref = fctx.func_decl.property()) {
            if (auto prop_decl = fctx.template get_field<"property_decl">(prop_ref->id)) {
                if (get_id(prop_decl->parent_struct) != get_id(fctx.func_decl.parent_format)) {
                    return std::string(fctx.identifier(prop_decl->parent_struct));
                }
            }
        }
        return std::nullopt;
    }

    bool variant_candidate_equal(auto&& visitor, ebm::TypeRef candidate, ebm::TypeRef target) {
        ebmgen::MappingTable& module_ = get_visitor(visitor).module_;
        if (get_id(candidate) == get_id(target)) {
            return true;
        }
        // if candidate is VARIANT, check its members
        auto maybe_candidate_type = module_.get_type(candidate);
        if (!maybe_candidate_type) {
            return false;
        }
        auto& candidate_type = *maybe_candidate_type;
        if (candidate_type.body.kind != ebm::TypeKind::VARIANT) {
            return false;
        }
        auto candidate_desc = candidate_type.body.variant_desc();
        if (!candidate_desc) {
            return false;
        }
        for (auto& member_ref : candidate_desc->members.container) {
            if (get_id(member_ref) == get_id(target)) {
                return true;
            }
        }
        return false;
    }

    // The getter of a union field casts the member to the variant, the setter casts the variant
    // to the member. Only the variants without a common type count: the others are that type.
    enum class VariantCast {
        none,
        to_variant,
        from_variant,
    };

    VariantCast variant_cast_of(auto&& ctx, ebm::TypeRef target, ebm::TypeRef source) {
        auto is_variant = [&](ebm::TypeRef ref) {
            auto type = ctx.get(ref);
            auto desc = type ? type->body.variant_desc() : nullptr;
            return desc && type->body.kind == ebm::TypeKind::VARIANT && is_nil(desc->common_type);
        };
        const bool to = is_variant(target);
        const bool from = is_variant(source);
        if (to == from) {
            return VariantCast::none;
        }
        return to ? VariantCast::to_variant : VariantCast::from_variant;
    }

    VariantCast variant_cast_of(auto&& ctx) {
        return variant_cast_of(ctx, ctx.type, ctx.type_cast_desc.from_type);
    }

    ebmgen::expected<size_t> variant_member_index(auto&& ctx, ebm::TypeRef variant_ref, ebm::TypeRef member) {
        MAYBE(variant, ctx.get(variant_ref));
        MAYBE(desc, variant.body.variant_desc());
        for (size_t i = 0; i < desc.members.container.size(); i++) {
            if (variant_candidate_equal(ctx, desc.members.container[i], member)) {
                return i;
            }
        }
        return ebmgen::unexpect_error("the type {} is not a member of the variant {}", get_id(member), get_id(variant_ref));
    }

    // A comparison of two integers of which one is a u64, for a language whose 64 bit integer is
    // signed: by `ult`, the function of the runtime for an unsigned `l < r`. nullopt for the other
    // operators.
    inline std::optional<std::string> unsigned_comparison(ebm::BinaryOp bop, std::string_view l, std::string_view r, std::string_view ult) {
        switch (bop) {
            case ebm::BinaryOp::less:
                return std::format("{}({}, {})", ult, l, r);
            case ebm::BinaryOp::greater:
                return std::format("{}({}, {})", ult, r, l);
            case ebm::BinaryOp::less_or_eq:
                return std::format("(!{}({}, {}))", ult, r, l);
            case ebm::BinaryOp::greater_or_eq:
                return std::format("(!{}({}, {}))", ult, l, r);
            default:
                return std::nullopt;
        }
    }

    // The functions of the runtime for the division and the remainder of integers: those for u64
    // (unsigned) and the others (rounded toward zero, with a check of the divisor)
    struct IntDivisionFunctions {
        std::string div;
        std::string mod;
        std::string udiv;
        std::string umod;
    };

    // The call of a function of `functions` for an integer division or remainder (nullopt for
    // the other operators). u64 if one of the two is a u64.
    inline std::optional<std::string> int_division_call(ebm::BinaryOp bop, bool u64, std::string_view l, std::string_view r, const IntDivisionFunctions& functions) {
        if (bop == ebm::BinaryOp::div) {
            return std::format("{}({}, {})", u64 ? functions.udiv : functions.div, l, r);
        }
        if (bop == ebm::BinaryOp::mod) {
            return std::format("{}({}, {})", u64 ? functions.umod : functions.mod, l, r);
        }
        return std::nullopt;
    }

    // The amount of a shift is a literal below 64: the shift operator of a language with 64 bit
    // integers gives the answer, where a function of the runtime is needed for the others
    // (64 and above give 0, or the sign).
    inline bool is_shift_literal_below_64(const ebm::Expression& amount) {
        auto v = amount.body.int_value();
        return v && v->value() < 64;
    }

    // The spelling of a SUB_BYTE_RANGE of a stream (not at an offset) for the default visitor:
    // a reader of the bytes read from the parent, or a writer whose bytes are checked against the
    // length and written to the parent. Each line ends with statement_end.
    struct SubByteRangeSpelling {
        std::string block_begin;   // e.g. "do {": empty for no block
        std::string block_end;     // e.g. "}"
        std::string length_decl;   // e.g. "let sub_len: Int = ": empty to repeat the length expression
        std::string length_name = "sub_len";
        std::string local_decl;    // e.g. "let ", before io and rs_start
        std::string statement_end; // e.g. ";"
        std::string reader_begin;  // e.g. "try BgnReader(": then the parent, read_method, "(", length, "))"
        std::string read_method;   // e.g. ".read"
        std::string writer_new;    // e.g. "BgnWriter()"
        std::string rs_start;      // e.g. "rs_start": the offset before the reader or writer
        std::string offset;        // e.g. "runtime_state.offset"
        std::string add = " + ";   // the addition to the offset
        std::string check_begin;   // e.g. "if (": then io, size, not_equal, length
        std::string size;          // e.g. ".size()"
        std::string not_equal = " != ";
        std::string check_end;     // e.g. ") {"
        std::string mismatch;      // e.g. "throw BgnError(\"length mismatch\")"
        std::string check_close;   // e.g. "}"
        std::string write_method;  // e.g. ".write(": then io, bytes, ")"
        std::string bytes;         // e.g. ".data"
    };

    // How a language holds the value of an integer (or enum) field, as answered by
    // Visitor::int_range_storage. It decides which part of an ENCODE_INT_RANGE check is written.
    enum class IntRangeStorage {
        exact,           // the type takes exactly the values of the width: no check
        wider_unsigned,  // an unsigned type wider than the width: the upper bound only (value < 0 is always false)
        other,           // signed or untyped, or not known: both bounds
    };

    // How a language holds the integers, for the answer of int_range_storage when a language does
    // not give its own
    enum class IntRangeModel {
        none,                  // nothing known: both bounds (IntRangeStorage::other)
        any_int64,             // one 64 bit integer for every width: exact at 64 bits, both bounds below
        power_of_two_storage,  // types of 8, 16, 32 and 64 bits (int_range_storage_in_power_of_two)
    };

    // The value an ENCODE_INT_RANGE check reads. For an enum, `value` is the enum value before
    // ebmgen widened it to 64 bits, and bits / is_signed are those of the base type of the enum.
    struct IntRangeTarget {
        ebm::ExpressionRef value;
        std::uint64_t bits = 0;
        bool is_signed = false;
        bool is_enum = false;
    };

    ebmgen::expected<IntRangeTarget> int_range_target(auto&& ctx, ebm::ExpressionRef target) {
        IntRangeTarget result{.value = target};
        MAYBE(expr, ctx.get(target));
        MAYBE(type, ctx.get(expr.body.type));
        if (auto cast = expr.body.type_cast_desc()) {
            MAYBE(from_type, ctx.get(cast->from_type));
            if (from_type.body.kind == ebm::TypeKind::ENUM) {
                MAYBE(base_ref, from_type.body.base_type());
                MAYBE(base_type, ctx.get(base_ref));
                MAYBE(base_size, base_type.body.size());
                result.value = cast->source_expr;
                result.bits = base_size.value();
                result.is_signed = base_type.body.kind == ebm::TypeKind::INT;
                result.is_enum = true;
                return result;
            }
        }
        MAYBE(size, type.body.size());
        result.bits = size.value();
        result.is_signed = type.body.kind == ebm::TypeKind::INT;
        return result;
    }

    // The bit group of the field that the value of an ENCODE_INT_RANGE check is read from, when the
    // value is a field of a bit group (null otherwise). A language that reads such a field through a
    // getter, and writes it only through the setter that ebmgen derives (which refuses a value that
    // does not fit), has nothing to check.
    const ebm::CompositeFieldDecl* int_range_composite(auto&& ctx, const IntRangeTarget& target) {
        auto member = ctx.template get_field<"member">(target.value);
        if (!member) {
            return nullptr;
        }
        auto id = ctx.template get_field<"body.id">(*member);
        if (!id) {
            return nullptr;
        }
        auto field = ctx.template get_field<"field_decl">(from_weak(*id));
        if (!field || !field->inner_composite()) {
            return nullptr;
        }
        auto composite = field->composite_field();
        if (!composite) {
            return nullptr;
        }
        return ctx.template get_field<"composite_field_decl">(from_weak(*composite));
    }

    // For a language that holds an integer of n bits in the smallest of its 8, 16, 32 and 64 bit
    // integers of the same sign (C, C++, Go, Rust, LLVM, hike, Wuffs).
    inline IntRangeStorage int_range_storage_in_power_of_two(const IntRangeTarget& target) {
        if (target.bits == 8 || target.bits == 16 || target.bits == 32 || target.bits == 64) {
            return IntRangeStorage::exact;
        }
        return target.is_signed ? IntRangeStorage::other : IntRangeStorage::wider_unsigned;
    }

    // The type that the variant holds for a field of the type member. The integers of a union of
    // several integers and other types are one member of it, with their common type: it is not
    // the type of the field then, and the value has to be converted.
    ebmgen::expected<ebm::TypeRef> variant_held_type(auto&& ctx, ebm::TypeRef variant_ref, ebm::TypeRef member) {
        MAYBE(index, variant_member_index(ctx, variant_ref, member));
        MAYBE(variant, ctx.get(variant_ref));
        MAYBE(desc, variant.body.variant_desc());
        const auto held = desc.members.container[index];
        MAYBE(held_type, ctx.get(held));
        if (auto held_desc = held_type.body.variant_desc(); held_desc && get_id(held) != get_id(member) && !is_nil(held_desc->common_type)) {
            return held_desc->common_type;
        }
        return held;
    }

    // `field = (member type)value` in the setter of a union field
    struct VariantUnwrap {
        ebm::ExpressionRef cast;
        ebm::ExpressionRef value;
        ebm::TypeRef variant;
        ebm::TypeRef member;
    };

    std::vector<VariantUnwrap> variant_unwraps_in(auto&& ctx, const ebm::Block& block) {
        std::vector<VariantUnwrap> unwraps;
        for (auto& ref : block.container) {
            auto stmt = ctx.get(ref);
            if (!stmt || stmt->body.kind != ebm::StatementKind::ASSIGNMENT) {
                continue;
            }
            auto value = ctx.get(*stmt->body.value());
            auto desc = value ? value->body.type_cast_desc() : nullptr;
            if (desc && variant_cast_of(ctx, value->body.type, desc->from_type) == VariantCast::from_variant) {
                unwraps.push_back({.cast = *stmt->body.value(), .value = desc->source_expr, .variant = desc->from_type, .member = value->body.type});
            }
        }
        return unwraps;
    }

    // Some languages name the accessors of a field `get_size` and `set_size` (C also puts the
    // format in front), so `fn get_size()` next to a union field `size` gives the same name
    // twice, which does not compile.
    // Renaming one would change what callers write, so this is an error to be solved in
    // the .bgn. A function may be written more than once (declaration and definition).
    ebmgen::expected<void> claim_function_name(auto&& ctx, const std::string& name) {
        auto describe = [&](ebm::StatementRef ref) -> ebmgen::expected<std::string> {
            MAYBE(func, ctx.template get_field<"func_decl">(ref));
            const char* what = "function";
            switch (func.kind) {
                case ebm::FunctionKind::PROPERTY_GETTER:
                case ebm::FunctionKind::COMPOSITE_GETTER:
                    what = "getter of the field";
                    break;
                case ebm::FunctionKind::PROPERTY_SETTER:
                case ebm::FunctionKind::COMPOSITE_SETTER:
                case ebm::FunctionKind::VECTOR_SETTER:
                    what = "setter of the field";
                    break;
                default:
                    break;
            }
            const auto* original = ctx.module().get_identifier(ref);  // without get_ and the like
            auto text = std::format("{} {}", what, original ? original->body.data : std::string(ctx.identifier(ref)));
            if (!is_nil(func.parent_format)) {
                text += std::format(" of {}", std::string(ctx.identifier(func.parent_format)));
            }
            auto& mapping = get_visitor(ctx).module_;
            auto loc = mapping.get_debug_loc(to_any_ref(ref));
            if (auto prop = func.property(); !loc && prop) {
                loc = mapping.get_debug_loc(to_any_ref(prop->id));
            }
            if (loc) {
                text += std::format(" (line {}, column {})", loc->line.value(), loc->column.value());
            }
            return text;
        };
        auto [it, inserted] = ctx.config().function_names.try_emplace(name, ctx.item_id);
        if (inserted || get_id(it->second) == get_id(ctx.item_id)) {
            return {};
        }
        MAYBE(first, describe(it->second));
        MAYBE(second, describe(ctx.item_id));
        return ebmgen::unexpect_error("name collision: {} and {} both become {}; rename one of them", first, second, name);
    }

    // Two types (formats and enums) whose names are one name in the language, after the letters that it
    // does not take are written as u<hex> (ADR 0044): `データ` and `Xデータ` in Go, `データ` and
    // `U30c7u30fcu30bf` in Dart. An error and not a renaming, as check_member_names.
    ebmgen::expected<void> check_type_names(auto&& ctx, const std::function<std::string(ebm::StatementKind, std::string_view)>& normalize) {
        std::unordered_map<std::string, std::pair<ebm::StatementRef, std::string>> seen;
        auto describe = [&](ebm::StatementRef ref, const std::string& name) {
            auto text = name;
            if (auto loc = ctx.module().get_debug_loc(to_any_ref(ref))) {
                text += std::format(" (line {}, column {})", loc->line.value(), loc->column.value());
            }
            return text;
        };
        for (auto& stmt : ctx.module().module().statements) {
            if (stmt.body.kind != ebm::StatementKind::STRUCT_DECL && stmt.body.kind != ebm::StatementKind::ENUM_DECL) {
                continue;
            }
            auto id = ctx.module().get_identifier(stmt.id);
            if (!id) {
                continue;
            }
            auto key = normalize(stmt.body.kind, id->body.data);
            auto [it, inserted] = seen.try_emplace(key, stmt.id, id->body.data);
            if (inserted || get_id(it->second.first) == get_id(stmt.id) || it->second.second == id->body.data) {
                continue;  // an imported format is declared again with the same name
            }
            return ebmgen::unexpect_error("name collision: {} and {} both become {}; rename one of them",
                                          describe(it->second.first, it->second.second), describe(stmt.id, id->body.data), key);
        }
        return {};
    }

    // Whether a field and an accessor of the same name (a method, or a getter) are the same name in a language
    enum class MemberFieldNames {
        shared_with_accessors,
        separate,
    };

    // src2json refuses a name that is used twice in one scope. The branches of a match are scopes of
    // their own, but their fields and functions become members of the format, next to its own fields and to those of
    // other matches. Two of them with one name do not compile, or the last one silently wins (Python, Ruby).
    // Like claim_function_name, this is an error and not a renaming.
    // normalize: the form in which two names are the same one in the language (Nim: the first letter
    // and the rest without case and `_`). Empty: the names as they are.
    ebmgen::expected<void> check_member_names(auto&& ctx, MemberFieldNames field_names, const std::function<std::string(std::string_view)>& normalize = {}) {
        struct Member {
            ebm::StatementRef ref;
            const char* what;
        };
        auto describe = [&](const Member& member, const std::string& name) {
            auto text = std::format("{} {}", member.what, name);
            auto loc = get_visitor(ctx).module_.get_debug_loc(to_any_ref(member.ref));
            if (auto property = ctx.template get_field<"property_decl">(member.ref)) {
                for (auto& branch : property->members.container) {
                    if (loc) {
                        break;
                    }
                    loc = get_visitor(ctx).module_.get_debug_loc(to_any_ref(branch));
                }
            }
            if (loc) {
                text += std::format(" (line {}, column {})", loc->line.value(), loc->column.value());
            }
            return text;
        };
        // A function in a branch is a method of the struct of that branch, but its self is the format
        std::unordered_map<std::uint64_t, std::vector<ebm::StatementRef>> functions;
        for (auto& stmt : ctx.module().module().statements) {
            auto func = stmt.body.func_decl();
            if (func && func->attribute.is_user_defined() && !is_nil(func->parent_format) &&
                func->kind != ebm::FunctionKind::ENCODE && func->kind != ebm::FunctionKind::DECODE) {
                functions[get_id(func->parent_format)].push_back(stmt.id);
            }
        }
        for (auto& stmt : ctx.module().module().statements) {
            auto decl = stmt.body.struct_decl();
            if (!decl) {
                continue;
            }
            std::unordered_map<std::string, std::pair<Member, std::string>> members;
            auto claim = [&](const Member& member) -> ebmgen::expected<void> {
                auto name = ctx.module().get_identifier(member.ref);
                if (!name) {
                    return {};  // the storage of a union or of bit fields
                }
                auto key = normalize ? normalize(name->body.data) : name->body.data;
                auto [it, inserted] = members.try_emplace(key, member, name->body.data);
                if (inserted || get_id(it->second.first.ref) == get_id(member.ref)) {
                    return {};
                }
                return ebmgen::unexpect_error("name collision: {} and {} are both members of {}; rename one of them",
                                              describe(it->second.first, it->second.second), describe(member, name->body.data),
                                              std::string(ctx.identifier(stmt.id)));
            };
            for (auto& ref : decl->fields.container) {
                if (auto composite = ctx.template get_field<"composite_field_decl">(ref)) {
                    for (auto& bit_field : composite->fields.container) {
                        MAYBE_VOID(claimed, claim({bit_field, "field"}));
                    }
                }
                else if (field_names == MemberFieldNames::shared_with_accessors) {
                    MAYBE_VOID(claimed, claim({ref, "field"}));
                }
            }
            if (auto properties = decl->properties()) {
                for (auto& ref : properties->container) {
                    // the others are the accessors of a vector or of bit fields
                    if (ctx.is(ebm::StatementKind::PROPERTY_DECL, ref)) {
                        MAYBE_VOID(claimed, claim({ref, "field in a branch"}));
                    }
                }
            }
            if (auto it = functions.find(get_id(stmt.id)); it != functions.end()) {
                for (auto& ref : it->second) {
                    MAYBE_VOID(claimed, claim({ref, "function"}));
                }
            }
        }
        return {};
    }

    // Is the cast one of a struct or an enum to the type it has? An integer is left out: in C a
    // cast to the own type is what cuts the result of an operation to its width.
    bool is_cast_to_own_type(auto&& ctx) {
        const auto kind = ctx.get_kind(ctx.type);
        return get_id(ctx.type) == get_id(ctx.type_cast_desc.from_type) &&
               (kind == ebm::TypeKind::STRUCT || kind == ebm::TypeKind::RECURSIVE_STRUCT || kind == ebm::TypeKind::ENUM);
    }

    enum class VectorCast {
        none,
        from_vector,  // the types are the same
        from_array,
    };

    // Is the cast one of an array or a vector to a vector of the same elements, like `<[]u8>(x)`?
    // The converter gives both the kind OTHER, so the types decide.
    ebmgen::expected<VectorCast> vector_cast_of(auto&& ctx) {
        if (is_nil(ctx.type_cast_desc.from_type)) {
            return VectorCast::none;
        }
        MAYBE(target, ctx.get(ctx.type));
        MAYBE(source, ctx.get(ctx.type_cast_desc.from_type));
        const bool is_vector = source.body.kind == ebm::TypeKind::VECTOR;
        if (target.body.kind != ebm::TypeKind::VECTOR || (!is_vector && source.body.kind != ebm::TypeKind::ARRAY)) {
            return VectorCast::none;
        }
        MAYBE(target_element, target.body.element_type());
        MAYBE(source_element, source.body.element_type());
        if (get_id(target_element) != get_id(source_element)) {
            return ebmgen::unexpect_error("unsupported cast to a vector with another type of element");
        }
        return is_vector ? VectorCast::from_vector : VectorCast::from_array;
    }

    struct UnwrapIndexResult {
        std::vector<ebm::ExpressionRef> index_layers;  // first element is the most outer, last element is the most inner
        std::vector<ebm::ExpressionRef> index;         // first element is the most outer, last element is the most inner
        ebm::ExpressionRef base_expression;
    };

    // first element is the most outer, last element is the most inner
    ebmgen::expected<UnwrapIndexResult> unwrap_index(auto&& visitor, ebm::ExpressionRef expr_ref) {
        UnwrapIndexResult result;
        result.base_expression = expr_ref;
        auto do_unwrap = [&](auto&& self, ebm::ExpressionRef ref) -> ebmgen::expected<void> {
            result.index_layers.push_back(ref);
            ebmgen::MappingTable& module_ = get_visitor(visitor).module_;
            MAYBE(expr, module_.get_expression(ref));
            if (expr.body.kind == ebm::ExpressionKind::INDEX_ACCESS) {
                MAYBE(base_expr_ref, expr.body.base());
                MAYBE(index, expr.body.index());
                result.index.push_back(index);
                return self(self, base_expr_ref);
            }
            else {
                return {};
            }
        };
        MAYBE_VOID(_, do_unwrap(do_unwrap, expr_ref));
        return result;
    }

    struct Metadata {
        const std::string_view name;
        const ebm::Metadata* const data;

        ebmgen::expected<std::string_view> get_string(auto&& visitor, size_t index) const {
            ebmgen::MappingTable& module_ = get_visitor(visitor).module_;
            if (index >= data->values.container.size()) {
                return ebmgen::unexpect_error("metadata {} has no value at index {}", name, index);
            }
            auto expr = module_.get_expression(data->values.container[index]);
            if (!expr) {
                return ebmgen::unexpect_error("metadata {} value expression not found", name);
            }
            auto str_value = expr->body.string_value();
            if (!str_value) {
                return ebmgen::unexpect_error("metadata {} value is not string literal", name);
            }
            MAYBE(string_lit, module_.get_string_literal(*str_value));
            return string_lit.body.data;
        }
    };

    enum class MetadataPriority {
        CommandFlag,  // get from visitor flags
        Metadata,     // get from metadata
    };

    struct MetadataSet {
        std::unordered_map<std::string_view, std::vector<Metadata>> items;

        const std::vector<Metadata>* get(std::string_view name) const {
            auto it = items.find(name);
            if (it != items.end()) {
                return &it->second;
            }
            return nullptr;
        }

        const Metadata* get_first(std::string_view name) const {
            auto it = items.find(name);
            if (it != items.end() && !it->second.empty()) {
                return &it->second[0];
            }
            return nullptr;
        }

        std::string_view get_first_string(auto&& visitor, std::string_view name, size_t index = 0) const {
            auto meta = get_first(name);
            if (!meta) {
                return {};
            }
            auto str = meta->get_string(visitor, index);
            if (!str) {
                return {};
            }
            return *str;
        }

        // ensure visitor is
        std::string_view get_flag_or_first_string(auto&& visitor, std::string_view name, MetadataPriority priority) const {
            if (priority == MetadataPriority::CommandFlag) {
                auto got = get_visitor(visitor).flags.get_config(name);
                if (!got.empty()) {
                    return got;
                }
                auto meta = get_first(name);
                if (!meta) {
                    return {};
                }
                auto str = meta->get_string(visitor, 0);
                if (str) {
                    return *str;
                }
                return {};
            }
            else {
                auto meta = get_first(name);
                if (!meta) {
                    return get_visitor(visitor).flags.get_config(name);
                }
                auto str = meta->get_string(visitor, 0);
                if (str) {
                    return *str;
                }
                return get_visitor(visitor).flags.get_config(name);
            }
        }

        ebmgen::expected<void> try_add_metadata(auto&& visitor, const ebm::Metadata* meta_decl) {
            ebmgen::MappingTable& module_ = get_visitor(visitor).module_;
            MAYBE(key_str, module_.get_identifier(meta_decl->name));
            items[key_str.body.data].push_back(Metadata{key_str.body.data, meta_decl});
            return {};
        }

        ebmgen::expected<void> try_add_metadata(auto&& visitor, ebm::StatementRef meta_ref) {
            ebmgen::MappingTable& module_ = get_visitor(visitor).module_;
            MAYBE(meta_stmt, module_.get_statement(meta_ref));
            auto meta_decl = meta_stmt.body.metadata();
            if (!meta_decl) {
                return {};
            }
            MAYBE(key_str, module_.get_identifier(meta_decl->name));
            items[key_str.body.data].push_back(Metadata{key_str.body.data, meta_decl});
            return {};
        }
    };

    ebmgen::expected<MetadataSet> get_metadata(auto&& visitor, ebm::StatementRef stmt_ref) {
        ebmgen::MappingTable& module_ = get_visitor(visitor).module_;
        MAYBE(statement, module_.get_statement(stmt_ref));
        MAYBE(block, statement.body.block());
        MetadataSet result;
        for (auto& meta_ref : block.container) {
            MAYBE_VOID(_, result.try_add_metadata(visitor, meta_ref));
        }
        return result;
    }

    ebmgen::expected<MetadataSet> get_global_metadata(auto&& visitor) {
        ebmgen::MappingTable& module_ = get_visitor(visitor).module_;
        MAYBE(entry_point, module_.get_entry_point());
        return get_metadata(visitor, entry_point.id);
    }

    // A setting that gives up a check or a common meaning for speed. Read in this order:
    // `config.<lang>.<name> = true|false` in the .bgn, the flag of the generator, and its default.
    ebmgen::expected<bool> read_bool_config(auto&& visitor, std::string_view name, bool flag) {
        auto& v = get_visitor(visitor);
        MAYBE(meta, get_global_metadata(visitor));
        auto key = std::format("config.{}.{}", v.flags.lang_name, name);
        if (auto found = meta.get_first(key)) {
            if (found->data->values.container.size() != 1) {
                return ebmgen::unexpect_error("{} takes one value, true or false", key);
            }
            MAYBE(expr, v.module_.get_expression(found->data->values.container[0]));
            auto value = expr.body.bool_value();
            if (!value) {
                return ebmgen::unexpect_error("{} takes true or false", key);
            }
            return *value != 0;
        }
        return flag;
    }

    // Whether the ENCODE_INT_RANGE checks are left out (ADR 0051), for speed.
    // Only the check of the range of a value: the checks that guard against broken
    // input (lengths, array bounds) are never left out.
    ebmgen::expected<bool> no_encode_range_check(auto&& visitor) {
        return read_bool_config(visitor, "no_encode_range_check", get_visitor(visitor).flags.no_encode_range_check);
    }

    // Whether the PEEK_VALUE checks are left out (ADR 0088), for speed: encode writes the next field
    // also when the value of the peeked one is another.
    ebmgen::expected<bool> no_peek_check(auto&& visitor) {
        return read_bool_config(visitor, "no_peek_check", get_visitor(visitor).flags.no_peek_check);
    }

    // Whether f32(x) and f16(x) are written as the plain conversion of the language (ADR 0058):
    // no check that a finite number stays finite, and no rounding to a width that the language
    // does not have. The check of u32(f) and the like stays.
    ebmgen::expected<bool> native_float_cast(auto&& visitor) {
        return read_bool_config(visitor, "native_float_cast", get_visitor(visitor).flags.native_float_cast);
    }

    // The numeric conversion of a TYPE_CAST context from or to a float.
    struct FloatCast {
        ebm::CastType kind;           // FLOAT_TO_INT, INT_TO_FLOAT or FLOAT_TO_FLOAT
        std::uint64_t to_bits = 0;    // the width of the result
        std::uint64_t from_bits = 0;  // the width of the source (64 for a usize)
        bool is_signed = false;       // of the integer
        bool native = false;          // see native_float_cast

        // The result needs a rounding to `to_bits` that the language does not do, because its
        // narrowest float has `narrowest` bits. An integer that the narrower float holds exactly
        // needs none.
        bool needs_rounding(std::uint64_t narrowest) const {
            if (native || kind == ebm::CastType::FLOAT_TO_INT || to_bits >= narrowest) {
                return false;
            }
            const std::uint64_t digits = to_bits == 16 ? 11 : 24;
            return kind == ebm::CastType::FLOAT_TO_FLOAT ? to_bits <= from_bits : from_bits - is_signed > digits;
        }
    };

    ebmgen::expected<std::optional<FloatCast>> float_cast(auto&& ctx, ebm::TypeRef target_type, const ebm::TypeCastDesc& cast) {
        const auto kind = cast.cast_kind;
        if (kind != ebm::CastType::FLOAT_TO_INT && kind != ebm::CastType::INT_TO_FLOAT && kind != ebm::CastType::FLOAT_TO_FLOAT) {
            return std::nullopt;
        }
        MAYBE(target, ctx.get(target_type));
        MAYBE(source, ctx.get(cast.from_type));
        MAYBE(target_size, target.body.size());
        auto source_size = source.body.size();
        MAYBE(native, native_float_cast(ctx));
        const auto& integer = kind == ebm::CastType::FLOAT_TO_INT ? target : source;
        return FloatCast{
            .kind = kind,
            .to_bits = target_size.value(),
            .from_bits = source_size ? source_size->value() : 64,
            .is_signed = integer.body.kind == ebm::TypeKind::INT,
            .native = native,
        };
    }

    // The conversion in a language that keeps every float in 64 bits, with the functions of its
    // runtime: f2i and f2u (toward zero, to an i64 or u64), u2f (the f64 of a u64), toF32 and toF16
    // (the nearest f32 or f16 of an f64), i2f32 and u2f32 (the f32 nearest to an i64 or u64, not
    // rounded twice). `to_f64` gives the f64 of any other integer.
    std::string float_cast_call(const FloatCast& cast, const std::string& source, std::string_view prefix, auto&& to_f64) {
        auto call = [&](std::string_view name, const std::string& argument) { return std::format("{}{}({})", prefix, name, argument); };
        const bool u64 = !cast.is_signed && (cast.kind == ebm::CastType::FLOAT_TO_INT ? cast.to_bits : cast.from_bits) == 64;
        if (cast.kind == ebm::CastType::FLOAT_TO_INT) {
            return call(u64 ? "f2u" : "f2i", source);
        }
        const bool rounds = cast.needs_rounding(64);
        if (rounds && cast.kind == ebm::CastType::INT_TO_FLOAT && cast.to_bits == 32 && cast.from_bits > 53) {
            return call(u64 ? "u2f32" : "i2f32", source);
        }
        std::string value = source;
        if (cast.kind == ebm::CastType::INT_TO_FLOAT) {
            value = u64 ? call("u2f", source) : to_f64(source);
        }
        return rounds ? call(cast.to_bits == 32 ? "toF32" : "toF16", value) : value;
    }

    ebmgen::expected<std::optional<FloatCast>> float_cast(auto&& ctx) {
        return float_cast(ctx, ctx.type, ctx.type_cast_desc);
    }

    // `/` and `%` of integers round toward zero (ADR 0056). For a language whose own operators
    // round down: whether this one has to be written in another way. Two unsigned operands give
    // the same value in both, and config.<lang>.native_division asks for the plain operator.
    ebmgen::expected<bool> needs_truncating_division(auto&& ctx) {
        if (ctx.bop != ebm::BinaryOp::div && ctx.bop != ebm::BinaryOp::mod) {
            return false;
        }
        bool is_signed = false;
        for (auto operand : {ctx.left, ctx.right}) {
            MAYBE(expr, ctx.get(operand));
            MAYBE(type, ctx.get(expr.body.type));
            if (type.body.kind == ebm::TypeKind::FLOAT) {
                return false;
            }
            is_signed = is_signed || type.body.kind == ebm::TypeKind::INT;
        }
        if (!is_signed) {
            return false;
        }
        MAYBE(native, read_bool_config(ctx, "native_division", get_visitor(ctx).flags.native_division));
        return !native;
    }

    // `minimum % -1` is 0 (ADR 0056), but C, C++, Rust, C# and LLVM fail in the division they do
    // for it. Whether a `%` can come to that: signed, and the divisor is not a literal.
    ebmgen::expected<bool> remainder_needs_minus_one_case(auto&& ctx) {
        if (ctx.bop != ebm::BinaryOp::mod || !ctx.is(ebm::TypeKind::INT, ctx.type)) {
            return false;
        }
        ebm::ExpressionRef divisor = ctx.right;
        for (;;) {
            MAYBE(expr, ctx.get(divisor));
            if (expr.body.kind == ebm::ExpressionKind::LITERAL_INT) {
                return false;
            }
            if (expr.body.kind == ebm::ExpressionKind::UNARY_OP && *expr.body.uop() == ebm::UnaryOp::minus_sign) {
                MAYBE(operand, ctx.get(*expr.body.operand()));
                auto value = operand.body.int_value();
                return !value || value->value() == 1;
            }
            if (expr.body.kind != ebm::ExpressionKind::TYPE_CAST) {
                return true;
            }
            divisor = expr.body.type_cast_desc()->source_expr;
        }
    }

    constexpr bool is_composite_func(ebm::FunctionKind kind) {
        switch (kind) {
            case ebm::FunctionKind::COMPOSITE_GETTER:
            case ebm::FunctionKind::COMPOSITE_SETTER:
                return true;
            default:
                return false;
        }
    }

    constexpr bool is_property_func(ebm::FunctionKind kind) {
        switch (kind) {
            case ebm::FunctionKind::PROPERTY_GETTER:
            case ebm::FunctionKind::PROPERTY_SETTER:
                return true;
            default:
                return false;
        }
    }

    constexpr bool is_setter_func(ebm::FunctionKind kind) {
        switch (kind) {
            case ebm::FunctionKind::PROPERTY_SETTER:
            case ebm::FunctionKind::COMPOSITE_SETTER:
            case ebm::FunctionKind::VECTOR_SETTER:
                return true;
            default:
                return false;
        }
    }

    constexpr bool is_getter_func(ebm::FunctionKind kind) {
        switch (kind) {
            case ebm::FunctionKind::PROPERTY_GETTER:
            case ebm::FunctionKind::COMPOSITE_GETTER:
                return true;
            default:
                return false;
        }
    }

    struct IfThen {
        std::optional<ebm::ExpressionRef> condition;
        ebm::StatementRef then_branch;
    };

    ebmgen::expected<std::vector<IfThen>> flatten_if_then(auto&& visitor, ebm::StatementRef stmt_ref) {
        ebmgen::MappingTable& module_ = get_visitor(visitor).module_;
        std::vector<IfThen> result;
        MAYBE(current_stmt, module_.get_statement(stmt_ref));
        const ebm::IfStatement* if_stmt = current_stmt.body.if_statement();
        if (!if_stmt) {
            return ebmgen::unexpect_error("not an if statement");
        }
        result.push_back(IfThen{if_stmt->condition.cond, if_stmt->then_block});
        while (true) {
            if (is_nil(if_stmt->else_block)) {
                break;
            }
            MAYBE(next_stmt, module_.get_statement(if_stmt->else_block));
            auto else_id = if_stmt->else_block;
            if_stmt = next_stmt.body.if_statement();
            if (!if_stmt) {
                result.push_back(IfThen{std::nullopt, else_id});
                break;
            }
            result.push_back(IfThen{if_stmt->condition.cond, if_stmt->then_block});
        }
        return result;
    }

    constexpr bool is_int_literal(auto&& kind) {  // argument maybe TypeKind or optional<TypeKind>
        return kind == ebm::ExpressionKind::LITERAL_INT || kind == ebm::ExpressionKind::LITERAL_INT64;
    }

    ebmgen::expected<std::optional<std::pair<ebm::TypeKind, ebm::TypeRef>>> may_cause_allocation_type(auto&& ctx, ebm::TypeRef type) {
        ebmgen::MappingTable& m = get_visitor(ctx).module_;
        MAYBE(t, m.get_type(type));
        switch (t.body.kind) {
            case ebm::TypeKind::INT:
            case ebm::TypeKind::UINT:
            case ebm::TypeKind::FLOAT:
            case ebm::TypeKind::BOOL: {
                return std::nullopt;
            }
            case ebm::TypeKind::VECTOR: {
                MAYBE(element_type_ref, t.body.element_type());
                MAYBE(child, may_cause_allocation_type(ctx, element_type_ref));
                if (child) {  // if element cause it, return it directly, no need to wrap with vector
                    return child;
                }
                return std::make_pair(t.body.kind, type);
            }
            case ebm::TypeKind::ARRAY: {
                MAYBE(element_type_ref, t.body.element_type());
                return may_cause_allocation_type(ctx, element_type_ref);
            }
            case ebm::TypeKind::STRUCT: {
                MAYBE(decl, ebmgen::access_field<"struct_decl">(m, t.body.id()));
                if (decl.is_fixed_size()) {
                    return std::nullopt;
                }
                return std::make_pair(t.body.kind, type);
            }
            case ebm::TypeKind::RECURSIVE_STRUCT: {
                return std::make_pair(t.body.kind, type);
            }
            case ebm::TypeKind::ENUM: {
                MAYBE(decl, ebmgen::access_field<"enum_decl">(m, t.body.id()));
                if (is_nil(decl.base_type)) {
                    return std::nullopt;
                }
                return may_cause_allocation_type(ctx, decl.base_type);
            }
            case ebm::TypeKind::PTR:
            case ebm::TypeKind::OPTIONAL: {
                MAYBE(inner_type_ref, t.body.inner_type());
                return may_cause_allocation_type(ctx, inner_type_ref);
            }
            default: {
                return std::make_pair(t.body.kind, type);
            }
        }
    }

    const ebm::VariantDesc* is_variant_like(auto&& visitor, ebm::TypeRef type_ref) {
        ebmgen::MappingTable& m = get_visitor(visitor).module_;
        auto type = m.get_type(type_ref);
        if (!type) {
            return nullptr;
        }
        if (auto desc = type->body.variant_desc()) {
            return desc;
        }
        if (auto desc = type->body.struct_union_desc()) {
            return &desc->variant_desc;
        }
        return nullptr;
    }
    // Emit method-like statements (properties, encode/decode, methods) for a struct.
    // ctx must be Context_Statement_STRUCT_DECL (or compatible).
    // w is the CodeWriter to write to.
    // Granular helpers extracted from emit_struct_methods so backends that
    // need to relocate or filter parts (e.g. ebm2rust pulling anon-inner
    // property accessors into the outer impl) can call only the pieces
    // they want, in whatever order.
    template <class CodeWriter>
    ebmgen::expected<void> emit_struct_properties(auto&& ctx, CodeWriter& w) {
        if (auto props = ctx.struct_decl.properties()) {
            for (const auto& prop_ref : props->container) {
                MAYBE(prop, ctx.visit(prop_ref));
                w.writeln(prop.to_writer());
            }
        }
        return {};
    }

    template <class CodeWriter>
    ebmgen::expected<void> emit_struct_codec(auto&& ctx, CodeWriter& w) {
        if (auto enc = ctx.struct_decl.encode_fn()) {
            if (ctx.config().struct_encode_start_wrapper) {
                MAYBE(encode_fn, ctx.config().struct_encode_start_wrapper(ctx, *enc));
                w.writeln(std::move(encode_fn.to_writer()));
            }
            else {
                MAYBE(encode_fn, ctx.visit(*enc));
                w.writeln(std::move(encode_fn.to_writer()));
            }
        }
        if (auto dec = ctx.struct_decl.decode_fn()) {
            if (ctx.config().struct_decode_start_wrapper) {
                MAYBE(decode_fn, ctx.config().struct_decode_start_wrapper(ctx, *dec));
                w.writeln(std::move(decode_fn.to_writer()));
            }
            else {
                MAYBE(decode_fn, ctx.visit(*dec));
                w.writeln(std::move(decode_fn.to_writer()));
            }
        }
        return {};
    }

    template <class CodeWriter>
    ebmgen::expected<void> emit_struct_user_methods(auto&& ctx, CodeWriter& w) {
        if (auto methods = ctx.struct_decl.methods()) {
            for (const auto& method_ref : methods->container) {
                if (ctx.config().struct_encode_without_checks_wrapper) {
                    MAYBE(func, ctx.template get_field<"func_decl">(method_ref));
                    if (is_encode_without_checks(ctx, func)) {
                        MAYBE(encode, ctx.config().struct_encode_without_checks_wrapper(ctx, method_ref));
                        w.writeln(encode.to_writer());
                        continue;
                    }
                }
                MAYBE(method, ctx.visit(method_ref));
                w.writeln(method.to_writer());
            }
        }
        return {};
    }

    // Convenience wrapper preserving the original call-all behavior.
    template <class CodeWriter>
    ebmgen::expected<void> emit_struct_methods(auto&& ctx, CodeWriter& w) {
        MAYBE_VOID(_p, emit_struct_properties(ctx, w));
        MAYBE_VOID(_c, emit_struct_codec(ctx, w));
        MAYBE_VOID(_m, emit_struct_user_methods(ctx, w));
        return {};
    }

    // The functions declared outside of all formats. A function of an imported module can be a
    // method of the struct of that module; such a function is written with the struct, so it is
    // not in the list.
    inline std::vector<ebm::StatementRef> functions_outside_of_structs(auto&& ctx) {
        std::unordered_set<std::uint64_t> methods;
        for (const auto& stmt : ctx.module().module().statements) {
            auto decl = stmt.body.struct_decl();
            if (!decl) {
                continue;
            }
            if (auto refs = decl->methods()) {
                for (const auto& ref : refs->container) {
                    methods.insert(get_id(ref));
                }
            }
        }
        std::vector<ebm::StatementRef> result;
        for (const auto& stmt : ctx.module().module().statements) {
            auto decl = stmt.body.func_decl();
            if (decl && decl->kind == ebm::FunctionKind::NORMAL && is_nil(decl->parent_format) && !methods.contains(get_id(stmt.id))) {
                result.push_back(stmt.id);
            }
        }
        return result;
    }

    // The variables outside of all functions, with the aliases of their declarations: an expression
    // can name the variable by one.
    ebmgen::expected<std::unordered_set<std::uint64_t>> global_variables_of(auto&& ctx) {
        std::unordered_set<std::uint64_t> result;
        for (const auto& stmt : ctx.module().module().statements) {
            if (stmt.body.kind != ebm::StatementKind::PROGRAM_DECL) {
                continue;
            }
            for (const auto& ref : stmt.body.block()->container) {
                MAYBE(declaration, ctx.get(ref));  // the reference can be an alias, too
                if (declaration.body.kind == ebm::StatementKind::VARIABLE_DECL) {
                    result.insert(get_id(declaration.id));
                }
            }
        }
        for (const auto& alias : ctx.module().module().aliases) {
            if (alias.hint == ebm::AliasHint::STATEMENT && result.contains(alias.to.id.value())) {
                result.insert(alias.from.id.value());
            }
        }
        return result;
    }

    // In C and C++ `main` is the entry point of the program, with a type of its own, so a function
    // of a format file cannot have that name. It gets the suffix that reserved words get.
    inline void rename_main_function(auto&& ctx) {
        for (const auto& ref : functions_outside_of_structs(ctx)) {
            if (ctx.identifier(ref) == "main") {
                ctx.module().directly_map_statement_identifier(ref, "main_");
            }
        }
    }

    // Walk the variant containment chain from a struct's fields outward
    // (depth-first) and collect every anon inner STRUCT_DECL reachable
    // through STRUCT_UNION-typed fields. Used by backends that need to
    // hoist inner-anon property accessors into the parent_format's scope
    // (e.g. ebm2rust outer impl, ebm2cpp outer class) so their bodies'
    // self/this references land on the right receiver. Language-agnostic
    // because it only looks at EBM structure.
    inline ebmgen::expected<void> collect_anon_inner_descendants(auto&& ctx, ebm::WeakStatementRef struct_ref, std::vector<ebm::WeakStatementRef>& out, std::unordered_set<std::uint64_t>& seen) {
        MAYBE(stmt, ctx.get(from_weak(struct_ref)));
        auto struct_decl_p = stmt.body.struct_decl();
        if (!struct_decl_p) {
            return {};
        }
        for (auto& field_ref : struct_decl_p->fields.container) {
            MAYBE(field_stmt, ctx.get(field_ref));
            auto field_decl_p = field_stmt.body.field_decl();
            if (!field_decl_p) {
                continue;
            }
            MAYBE(field_type, ctx.get(field_decl_p->field_type));
            if (field_type.body.kind != ebm::TypeKind::STRUCT_UNION) {
                continue;
            }
            auto desc_p = field_type.body.struct_union_desc();
            if (!desc_p) {
                continue;
            }
            for (auto& member_type_ref : desc_p->variant_desc.members.container) {
                MAYBE(member_type, ctx.get(member_type_ref));
                if (member_type.body.kind != ebm::TypeKind::STRUCT) {
                    continue;
                }
                auto member_struct_weak_p = member_type.body.id();
                if (!member_struct_weak_p) {
                    continue;
                }
                auto member_struct_weak = *member_struct_weak_p;
                if (seen.contains(get_id(member_struct_weak))) {
                    continue;
                }
                seen.insert(get_id(member_struct_weak));
                out.push_back(member_struct_weak);
                MAYBE_VOID(_, collect_anon_inner_descendants(ctx, member_struct_weak, out, seen));
            }
        }
        return {};
    }

    // Whether any anon inner descendant (see collect_anon_inner_descendants)
    // of ctx's struct declares properties. Lets backends that wrap the
    // hoisted accessors in a dedicated scope (e.g. ebm2rust's outer impl
    // block) decide whether to open that scope before emitting.
    inline ebmgen::expected<bool> has_anon_inner_properties(auto&& ctx) {
        std::vector<ebm::WeakStatementRef> descendants;
        std::unordered_set<std::uint64_t> seen;
        ebm::WeakStatementRef self_weak{};
        self_weak.id = ctx.item_id;
        MAYBE_VOID(_collect, collect_anon_inner_descendants(ctx, self_weak, descendants, seen));
        for (auto& inner_ref : descendants) {
            MAYBE(inner_stmt, ctx.get(from_weak(inner_ref)));
            auto inner_decl_p = inner_stmt.body.struct_decl();
            if (inner_decl_p && inner_decl_p->has_properties()) {
                return true;
            }
        }
        return false;
    }

    // Emit the property accessors of every anon inner descendant of ctx's
    // struct into w, so they land on the outer (parent_format) scope and
    // their self/this references resolve against the outer instance.
    // Name-prefixing of the accessors is each backend's responsibility
    // (function_definition_start_wrapper / MEMBER_ACCESS hooks).
    // use_writeln=false packs the accessors with write (python-style blocks
    // that already end with their own newline).
    template <class CodeWriter>
    ebmgen::expected<void> emit_anon_inner_properties(auto&& ctx, CodeWriter& w, bool use_writeln = true) {
        std::vector<ebm::WeakStatementRef> descendants;
        std::unordered_set<std::uint64_t> seen;
        ebm::WeakStatementRef self_weak{};
        self_weak.id = ctx.item_id;
        MAYBE_VOID(_collect, collect_anon_inner_descendants(ctx, self_weak, descendants, seen));
        for (auto& inner_ref : descendants) {
            MAYBE(inner_stmt, ctx.get(from_weak(inner_ref)));
            auto inner_decl_p = inner_stmt.body.struct_decl();
            if (!inner_decl_p || !inner_decl_p->has_properties()) {
                continue;
            }
            auto inner_props = inner_decl_p->properties();
            if (!inner_props) {
                continue;
            }
            for (auto& prop_ref : inner_props->container) {
                MAYBE(prop_w, ctx.visit(prop_ref));
                if (use_writeln) {
                    w.writeln(prop_w.to_writer());
                }
                else {
                    w.write(prop_w.to_writer());
                }
            }
        }
        return {};
    }

    // The type of the value of an expression: a cast to an optional is not written, and the value
    // is of the type before it
    ebmgen::expected<ebm::TypeRef> effective_type(auto&& ctx, const ebm::ExpressionRef& ref) {
        MAYBE(expr, ctx.get(ref));
        if (expr.body.kind == ebm::ExpressionKind::OPTIONAL_OF || expr.body.kind == ebm::ExpressionKind::ADDRESS_OF) {
            MAYBE(target, expr.body.target_expr());
            return effective_type(ctx, target);
        }
        if (auto desc = expr.body.type_cast_desc(); desc && !desc->cast_call()) {
            MAYBE(to, ctx.get(expr.body.type));
            MAYBE(from, ctx.get(desc->from_type));
            if (to.body.kind == ebm::TypeKind::OPTIONAL && from.body.kind != ebm::TypeKind::OPTIONAL) {
                return desc->from_type;
            }
        }
        return expr.body.type;
    }

    // The name of a getter: a field of the format of the same name (a union member of the same
    // name as a field) makes it `name_`
    std::string accessor_name(auto&& ctx, const ebm::StatementRef& format, std::string name) {
        auto decl = ctx.template get_field<"struct_decl">(format);
        if (!decl) {
            return name;
        }
        for (auto& f : decl->fields.container) {
            if (ctx.get_kind(f) == ebm::StatementKind::FIELD_DECL && ctx.identifier(f) == name) {
                return name + "_";
            }
        }
        return name;
    }

    // The element type of an array type, if it is one
    std::optional<ebm::TypeRef> element_type_of(auto&& ctx, const ebm::TypeRef& type_ref) {
        auto type = ctx.get(type_ref);
        if (!type || (type->body.kind != ebm::TypeKind::ARRAY && type->body.kind != ebm::TypeKind::VECTOR)) {
            return std::nullopt;
        }
        if (auto elem = type->body.element_type()) {
            return *elem;
        }
        return std::nullopt;
    }

    // The value of a member of an enum, as the code of the language: a member whose value is
    // another member has the value of it
    ebmgen::expected<std::string> enum_member_value(auto&& ctx, ebm::StatementRef member_ref) {
        MAYBE(member, ctx.template get_field<"enum_member_decl">(member_ref));
        MAYBE(value, ctx.get(member.value));
        if (value.body.kind == ebm::ExpressionKind::IDENTIFIER) {
            MAYBE(id, value.body.id());
            if (ctx.template get_field<"enum_member_decl">(from_weak(id))) {
                return enum_member_value(ctx, from_weak(id));
            }
        }
        if (value.body.kind == ebm::ExpressionKind::ENUM_MEMBER) {
            MAYBE(m, value.body.member());
            MAYBE(m_expr, ctx.get(m));
            if (auto id = m_expr.body.id()) {
                return enum_member_value(ctx, from_weak(*id));
            }
        }
        MAYBE(s, ctx.visit(member.value));
        return s.to_string();
    }

    // The enum of a type, if it is an enum type
    ebmgen::expected<std::optional<ebm::StatementRef>> enum_of(auto&& ctx, const ebm::TypeRef& type_ref) {
        MAYBE(type, ctx.get(type_ref));
        if (type.body.kind != ebm::TypeKind::ENUM) {
            return std::nullopt;
        }
        MAYBE(id, type.body.id());
        return from_weak(id);
    }

    // u64, or a count or a length (usize), which is unsigned too: a u64 cast to it keeps its bits
    inline bool is_u64(const ebm::Type& t) {
        auto size = t.body.size();
        return t.body.kind == ebm::TypeKind::USIZE || (t.body.kind == ebm::TypeKind::UINT && size && size->value() == 64);
    }

    // The lowered statements of an integer or a float of whole bytes only take or give its bytes one
    // by one. Those of a field in a group of bits take it from the bits of the group.
    inline bool whole_bytes_lowering(const ebm::LoweredIOStatement* lowered) {
        if (!lowered) {
            return true;
        }
        switch (lowered->lowering_type) {
            case ebm::LoweringIOType::INT_TO_BYTE_ARRAY:
            case ebm::LoweringIOType::ENUM_UNDERLYING_TO_INT:
            case ebm::LoweringIOType::FLOAT_TO_BYTE_ARRAY:
                return true;
            default:
                return false;
        }
    }

    // An integer or a float of whole bytes, as a runtime reads or writes it at once
    struct ScalarIO {
        enum class Kind {
            uint,   // an unsigned integer (or an enum of one) of 1 to 8 bytes
            int_,   // a signed integer (or an enum of one) of 1 to 8 bytes
            float_  // a float of 4 or 8 bytes
        };
        Kind kind = Kind::uint;
        std::uint64_t bytes = 0;
        ebm::Endian endian = ebm::Endian::big;  // little, big (unspec too) or native

        // the name of the method of the runtimes that read or write it: uint, int or float
        constexpr std::string_view method() const {
            switch (kind) {
                case Kind::int_:
                    return "int";
                case Kind::float_:
                    return "float";
                default:
                    return "uint";
            }
        }

        // the spelling of the language for each order of the bytes
        std::string order(std::string_view little, std::string_view big, std::string_view native) const {
            return std::string(endian == ebm::Endian::little ? little : endian == ebm::Endian::native ? native
                                                                                                         : big);
        }
    };

    // How an integer or a float of whole bytes is read or written at once; nothing if it is not one
    // (the lowered statements read or write it)
    ebmgen::expected<std::optional<ScalarIO>> scalar_io_of(auto&& ctx, const ebm::TypeRef& type_ref, const ebm::IOAttribute& attribute, const ebm::Size& size) {
        MAYBE(type, ctx.get(type_ref));
        ScalarIO io;
        switch (attribute.endian()) {
            case ebm::Endian::little:
                io.endian = ebm::Endian::little;
                break;
            case ebm::Endian::big:
            case ebm::Endian::unspec:
                io.endian = ebm::Endian::big;
                break;
            case ebm::Endian::native:
                io.endian = ebm::Endian::native;
                break;
            default:
                return std::nullopt;
        }
        if (size.unit != ebm::SizeUnit::BYTE_FIXED || !size.size()) {
            return std::nullopt;
        }
        io.bytes = size.size()->value();
        switch (type.body.kind) {
            case ebm::TypeKind::INT:
            case ebm::TypeKind::UINT:
            case ebm::TypeKind::ENUM:
                if (io.bytes < 1 || io.bytes > 8) {
                    return std::nullopt;
                }
                io.kind = attribute.sign() ? ScalarIO::Kind::int_ : ScalarIO::Kind::uint;
                return io;
            case ebm::TypeKind::FLOAT:
                if (io.bytes != 4 && io.bytes != 8) {
                    return std::nullopt;
                }
                io.kind = ScalarIO::Kind::float_;
                return io;
            default:
                return std::nullopt;
        }
    }

    // The letters of a name that is not ASCII (ADR 0044, the letters of a name). No table of Unicode is
    // brought in: the ranges below are small, and a letter outside of them is written as `u<hex>`.

    // The code points of a UTF-8 name, each with its bytes
    inline std::vector<std::pair<std::uint32_t, std::string_view>> utf8_code_points(std::string_view name) {
        std::vector<std::pair<std::uint32_t, std::string_view>> result;
        for (size_t i = 0; i < name.size();) {
            const auto first = static_cast<unsigned char>(name[i]);
            const size_t size = std::min(first < 0x80 ? size_t(1) : first < 0xe0 ? 2 : first < 0xf0 ? 3 : 4, name.size() - i);
            std::uint32_t code = size == 1 ? first : first & (0xffu >> (size + 1));
            for (size_t k = 1; k < size; k++) {
                code = code << 6 | (static_cast<unsigned char>(name[i + k]) & 0x3fu);
            }
            result.emplace_back(code, name.substr(i, size));
            i += size;
        }
        return result;
    }

    // The name with every letter that keep does not take written as `u<hex>` (🎅 is u1f385)
    inline std::string escape_name_letters(std::string_view name, const std::function<bool(std::uint32_t)>& keep) {
        std::string result;
        for (auto& [code, bytes] : utf8_code_points(name)) {
            if (keep(code)) {
                result += bytes;
            }
            else {
                result += std::format("u{:x}", code);
            }
        }
        return result;
    }

    // A letter of a name in most languages: ASCII letters, digits and `_`, the letters of Latin-1 and of
    // Latin Extended-A, Greek, Cyrillic, kana and the CJK ideographs. Not an emoji or a sign.
    inline bool is_common_name_letter(std::uint32_t code) {
        const auto in = [&](std::uint32_t from, std::uint32_t to) { return from <= code && code <= to; };
        if (code < 0x80) {
            return in('a', 'z') || in('A', 'Z') || in('0', '9') || code == '_';
        }
        return (in(0xc0, 0xff) && code != 0xd7 && code != 0xf7) || in(0x100, 0x17f) ||
               in(0x386, 0x386) || in(0x388, 0x3ce) || in(0x400, 0x481) || in(0x48a, 0x4ff) ||
               in(0x3041, 0x3096) || in(0x30a1, 0x30fa) || code == 0x30fc || in(0x4e00, 0x9fff);
    }

    // Whether the letter is a capital letter (Unicode Lu) of ASCII, Latin-1, Latin Extended-A, Greek or
    // Cyrillic. É and Σ are; サ, é and 🎅 are not.
    inline bool is_small_range_upper(std::uint32_t code) {
        const auto in = [&](std::uint32_t from, std::uint32_t to) { return from <= code && code <= to; };
        const bool even = code % 2 == 0;
        return in('A', 'Z') || (in(0xc0, 0xde) && code != 0xd7) ||
               (in(0x100, 0x137) && even) || (in(0x139, 0x148) && !even) || (in(0x14a, 0x177) && even) ||
               code == 0x178 || (in(0x179, 0x17e) && !even) ||
               code == 0x386 || in(0x388, 0x38a) || code == 0x38c || in(0x38e, 0x38f) || (in(0x391, 0x3ab) && code != 0x3a2) ||
               in(0x400, 0x42f);
    }

    // The first code point of a name (0 if it is empty)
    inline std::uint32_t first_code_point(std::string_view name) {
        auto points = utf8_code_points(name.substr(0, std::min<size_t>(name.size(), 4)));
        return points.empty() ? 0 : points.front().first;
    }

    // The names of a language of classes in which a format is a class with its own encode and decode
    // (hook_proposal A3)
    struct IdentifierModifierOptions {
        // the words of the language: a name of any kind that is one gets "_" after it until it is not
        std::unordered_set<std::string> keywords;
        // a name of the language's own after the words; returns true if it named it (nothing else is done)
        std::function<bool(ebm::StatementKind kind, std::string& name)> special;
        // the names that a type or a function outside of a format must not be (the types of the
        // language and of the runtime): "_" after it until it is not one
        std::unordered_set<std::string> top_level_reserved;
        // the letters of the language, before everything else (escape_name_letters)
        std::function<void(ebm::StatementKind kind, std::string& name)> letters;
    };

    // Sets the modifier of the names:
    //  - a word of the language gets "_" after it
    //  - the encode and decode of a format (ENCODE and DECODE) get "_" before them: they take a reader
    //    or a writer of the file, and the public ones of the same names take and give bytes
    //  - a method named encode or decode gets "_" after it
    //  - a type and a function outside of a format get "_" after a name of top_level_reserved, and
    //    after a name that another one of them has (config().declared_names keeps them)
    // InitialContext is the context of the generator for the visitor.
    template <class InitialContext>
    void set_class_identifier_modifier(auto&& ctx, IdentifierModifierOptions options) {
        ctx.module().set_identifier_modifier([&visitor = ctx.visitor, options = std::move(options)](ebm::StatementRef ref, std::string& name) {
            InitialContext ictx{.visitor = visitor};
            const auto kind = ictx.get_kind(ref);
            if (options.letters && kind) {
                options.letters(*kind, name);
            }
            while (options.keywords.contains(name)) {
                name += "_";
            }
            if (options.special && kind && options.special(*kind, name)) {
                return;
            }
            if (kind == ebm::StatementKind::FUNCTION_DECL) {
                auto decl = ictx.template get_field<"func_decl">(ref);
                if (decl && (decl->kind == ebm::FunctionKind::ENCODE || decl->kind == ebm::FunctionKind::DECODE)) {
                    name.insert(0, "_");
                    return;
                }
                if (!decl || !is_nil(decl->parent_format)) {
                    if (name == "encode" || name == "decode") {
                        name += "_";
                    }
                    return;
                }
            }
            if (kind == ebm::StatementKind::STRUCT_DECL || kind == ebm::StatementKind::ENUM_DECL || kind == ebm::StatementKind::FUNCTION_DECL) {
                while (options.top_level_reserved.contains(name)) {
                    name += "_";
                }
                auto& declared = ictx.config().declared_names;
                while (true) {
                    auto [it, inserted] = declared.emplace(name, get_id(ref));
                    if (inserted || it->second == get_id(ref)) {
                        break;
                    }
                    name += "_";
                }
            }
        });
    }

}  // namespace ebmcodegen::util

#include "value_copy.hpp"
