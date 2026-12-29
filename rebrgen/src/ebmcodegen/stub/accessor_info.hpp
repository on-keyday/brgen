/*license*/
#pragma once
#include <string>
#include <vector>
#include <cstdint>

// The getters and setters of the structs of the generated code, written to the --test-info
// file as "accessors". unictest copies a decoded object into a new one through them and
// encodes both (see docs/unictest_accessor.md). accessor_collect.hpp walks the EBM, the same
// for every language; the language records the names it wrote its getters and setters with.
namespace ebmcodegen {
    // How the language wrote a getter or setter function: recorded where the name is decided
    // (Output::accessor_functions), so that the list says the name that is in the code.
    struct AccessorName {
        std::string name;
        std::string style;    // method | property
        std::string returns;  // a setter: none | bool | result; a getter: empty, or pointer | optional (absent: another arm) | value
    };

    struct AccessorItem {
        std::string name;  // the identifier of the field or property in the language
        // field: a member of the struct; packed: a field packed with others into one integer
        // (read and written through the getter and setter of the composite); property: a
        // union member (getter / setter of the PropertyDecl); vector_setter: the setter of an
        // array that sets its length field too
        std::string kind;
        std::string type;          // see accessor_type_descriptor
        std::string getter;        // identifier of the getter function (packed, property), or empty
        std::string setter;        // identifier of the setter function (packed, property, vector_setter), or empty
        std::string get_style;     // how the language reads it: field | method | property | none
        std::string get_name;      // the name read
        std::string set_style;     // field | method | property | none
        std::string set_name;      // the name written
        std::string set_returns;   // what a setter method returns: none | bool | result
        std::string get_returns;   // what a getter returns, when the language says: pointer | optional (null or empty: the arm is not the current one) | value
        std::string skip;          // not copied, and why (empty: copied)
        std::string length_field;  // vector_setter: the name of the length field it sets (empty: none known)
        std::string vector_field;  // vector_setter: the name of the array field it sets
        std::uint64_t getter_id = 0;  // the FunctionDecl of the getter (0: none); not written
        std::uint64_t setter_id = 0;  // the FunctionDecl of the setter (0: none); not written
    };

    inline void as_json(const AccessorItem& item, auto&& obj) {
        auto field = obj.object();
        field("name", item.name);
        field("kind", item.kind);
        field("type", item.type);
        field("getter", item.getter);
        field("setter", item.setter);
        field("get_style", item.get_style);
        field("get_name", item.get_name);
        field("set_style", item.set_style);
        field("set_name", item.set_name);
        field("set_returns", item.set_returns);
        field("get_returns", item.get_returns);
        field("skip", item.skip);
        field("length_field", item.length_field);
        field("vector_field", item.vector_field);
    }

    // a function of the .bgn on the struct, for the "calls" of an input of unictest
    struct AccessorMethod {
        std::string name;                 // the identifier in the language
        std::string bgn_name;             // the name in the .bgn, which the "calls" of an input use
        std::vector<std::string> params;  // the type descriptors of the parameters
        std::string returns;              // the type descriptor of the result ("other:VOID" for none)
        bool can_fail = false;            // a call of it can fail (ADR 0057)
    };

    inline void as_json(const AccessorMethod& m, auto&& obj) {
        auto field = obj.object();
        field("name", m.name);
        field("bgn_name", m.bgn_name);
        field("params", m.params);
        field("returns", m.returns);
        field("can_fail", m.can_fail);
    }

    struct AccessorStruct {
        std::uint64_t id = 0;  // the StatementRef of the struct: struct#<id> in the type descriptors
        std::string name;      // the identifier of the struct in the language
        std::vector<AccessorItem> items;
        std::vector<AccessorMethod> methods;
    };

    inline void as_json(const AccessorStruct& s, auto&& obj) {
        auto field = obj.object();
        field("id", s.id);
        field("name", s.name);
        field("items", s.items);
        field("methods", s.methods);
    }
}  // namespace ebmcodegen
