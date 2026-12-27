/*license*/
#pragma once
#include "load_json.h"
#include <core/ast/traverse.h>
#include <filesystem>
#include <memory>
#include <set>
#include <file/file_view.h>

// These generators write an expression that they do not know as nothing.
inline bool has_bit_cast(const std::shared_ptr<brgen::ast::Node>& root) {
    std::set<const brgen::ast::Node*> visited;
    auto find = [&](auto&& find, auto&& node) -> bool {
        if (!node || !visited.insert(std::to_address(node)).second) {
            return false;
        }
        if (brgen::ast::as<brgen::ast::BitCast>(node)) {
            return true;
        }
        bool found = false;
        brgen::ast::traverse(node, [&](auto&& child) {
            found = found || find(find, child);
        });
        return found;
    };
    return find(find, root);
}

template <class T>
int do_generate(const auto& flags, brgen::request::GenerateSource& req, T&& input, auto&& cb) {
    auto res = load_json(req.id, req.name, std::forward<T>(input));
    if (!res) {
        return 1;
    }
    if (has_bit_cast(res)) {
        send_error_and_end(req.id, req.name, ": from_bits() and to_bits() are not supported by this generator");
        return 1;
    }
    return cb(flags, req, res);
}

int generate_from_file(const auto& flags, auto&& cb) {
    if (flags.args.empty()) {
        print_error("no input file");
        return 1;
    }
    if (flags.args.size() > 1) {
        print_error("too many input files");
        return 1;
    }
    auto name = flags.args[0];
    futils::file::View view;
    if (!view.open(name)) {
        print_error("cannot open file ", name);
        return 1;
    }
    std::filesystem::path path{name};
    auto u8name = path.filename().replace_extension().generic_u8string();
    brgen::request::GenerateSource req;
    req.id = 0;
    req.name = std::string(reinterpret_cast<const char*>(u8name.data()), u8name.size());
    send_as_text = true;
    return do_generate(flags, req, view, cb);
}
