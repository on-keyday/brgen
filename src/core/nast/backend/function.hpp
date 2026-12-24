/*license*/
#pragma once
#include "../lowering/match_to_if.hpp"
#include "../node/error.h"
#include "../node/traverse.h"
#include "../node/util.h"

#include <optional>

// .bgn の fn を言語の関数にするときの、言語に依らない判定。
//
// 対象は読み書きの無い、失敗しない fn (docs/size_and_lowering.md の nast2go の fn の節)。
// 呼び出しは失敗しないので式のまま綴れる。断る理由の文は nast2go が出していた文面と
// 同じにする (nast2go をここへ切り替えても出力が変わらないように)。
//
// 綴り (名前・型・ゼロ値・式だけの文を「偽なら既定値を返す」に組む形) は言語の側。

namespace brgen::nast::backend {

    // 本体の最後が return か、抜ける break の無い条件なしのループか。
    inline bool ends_terminal(Arena& a, Node<Body> b) {
        if (!b || b.ref(a)->statements.empty()) {
            return false;
        }
        auto last = b.ref(a)->statements.back();
        if (last.as_any<Return>()) {
            return true;
        }
        auto loop = last.as_any<Loop>();
        if (!loop || loop.ref(a)->condition) {
            return false;
        }
        // このループを抜ける break (入れ子のループの中のものは数えない)。
        bool breaks = false;
        visit_all(a, loop.ref(a)->body, [&](NodeAny n) {
            if (n.as_any<Loop>() || n.as_any<RangeLoop>()) {
                return false;
            }
            if (n.as_any<Break>()) {
                breaks = true;
            }
            return !breaks;
        });
        return !breaks;
    }

    // 型が format の値なら、その format。
    inline Node<Format> format_of(Arena& a, Node<Type> t) {
        auto s = strip_wrappers(a, t).as_any<StructType>();
        return s ? s.ref(a)->base.as_any<Format>() : Node<Format>{};
    }

    // 関数として呼べる fn か。トップレベルの fn だけ (format のメソッドを除く)。
    // メソッドは method_owner / callee_method で別に扱う (メソッドを綴らない言語は
    // callee_fn だけを見れば、メソッドの呼び出しを関数の呼び出しと取り違えない)。
    inline bool callable_fn(Arena& a, Node<Function> fn) {
        return fn && !fn.ref(a)->belong.as_any<Format>();
    }

    // 呼び出しの先が、関数として呼べる fn ならそれ。through_imports なら、import した
    // モジュールの fn (`utf8.isUTF8(x)`。メンバの解決先がトップレベルの fn) も含める。
    inline Node<Function> callee_fn(Arena& a, SideTables& tables, Node<Call> c, bool through_imports = false) {
        auto callee = strip_paren(a, c.ref(a)->callee);
        const Resolution* res = nullptr;
        if (auto ref = callee.as_any<Reference>()) {
            res = tables.table<Resolution>().get(ref.ref(a)->name);
        }
        else if (auto m = callee.as_any<MemberAccess>(); m && through_imports) {
            res = tables.table<Resolution>().get(m.ref(a)->member);
        }
        auto fn = res ? res->target.as_any<Function>() : Node<Function>{};
        if (!callable_fn(a, fn)) {
            return nullref;
        }
        return fn;
    }

    // 読み書きの無い、失敗しない fn か。そうでなければ断る理由。
    // format_parameters: format 型の引数を値として受け取れる言語 (nast2go) は true。
    inline expected<void> check_plain_function(Arena& a, SideTables& tables, Node<Function> fn, bool format_parameters = false) {
        auto r = fn.ref(a);
        if (auto* req = tables.table<Requirements>().get(fn)) {
            if (req->decode_peek || req->decode_backward || req->decode_remain || req->decode_offset ||
                !req->decode_state_read.empty() || !req->decode_state_write.empty()) {
                return unexpect_loc_error(fn, "fn {} uses the stream or state variables", name_of(a, fn));
            }
        }
        std::optional<expected<void>> bad;
        visit_all(a, r->body, [&](NodeAny n) {
            if (n.as_any<SpecialLiteral>()) {
                bad = unexpect_loc_error(n, "fn {} uses input / output", name_of(a, fn));
            }
            else if (n.as_any<ExplicitError>()) {
                bad = unexpect_loc_error(n, "fn {} can fail (error())", name_of(a, fn));
            }
            return !bad;
        });
        if (bad) {
            return std::move(*bad);
        }
        for (auto& prm : r->parameters) {
            if (!format_parameters && format_of(a, prm.ref(a)->type)) {
                return unexpect_loc_error(prm, "fn parameter of a format type");
            }
        }
        if (r->return_type && format_of(a, r->return_type)) {
            return unexpect_loc_error(fn, "fn returning a format");
        }
        return {};
    }

    // 本体がどの道でも return で終わるか。最後の文が return / 抜けないループか、default の
    // ある分岐で全部の腕がそうなっているもの (Go の "missing return"、TS の TS2366)。
    inline bool returns_on_all_paths(Arena& a, SideTables& tables, Node<Body> b) {
        if (!b || b.ref(a)->statements.empty()) {
            return false;
        }
        auto last = b.ref(a)->statements.back();
        if (last.as_any<Return>()) {
            return true;
        }
        if (auto c = last.as_any<ConditionalExpr>()) {
            if (auto m = c.as_any<Match>()) {
                lowering::Context lc{a, tables};
                c = lowering::lower_match(lc, m);
                if (!c) {
                    return false;
                }
            }
            bool has_default = false;
            for (auto& blk : c.ref(a)->blocks) {
                auto cs = blk.as_any<ConditionalStatement>();
                has_default = has_default || !cs || is_default_cond(a, cs.ref(a)->condition);
                if (!returns_on_all_paths(a, tables, blk.ref(a)->body)) {
                    return false;
                }
            }
            return has_default;
        }
        return ends_terminal(a, b);
    }

    // 本体の中で、自分の field (self か field の名前、またはそれを根にする
    // メンバ / 添字の連鎖) へ代入している文。無ければ空。fn encode とメソッドの検査が使う。
    inline NodeAny assigns_own_field(Arena& a, SideTables& tables, Node<Body> body) {
        NodeAny bad;
        visit_all(a, body, [&](NodeAny n) {
            auto as = n.as_any<Assign>();
            if (!as) {
                return true;
            }
            auto root = strip_paren(a, as.ref(a)->assignee);
            for (;;) {
                if (auto m = root.as_any<MemberAccess>()) {
                    root = strip_paren(a, m.ref(a)->base);
                }
                else if (auto ix = root.as_any<Index>()) {
                    root = strip_paren(a, ix.ref(a)->base);
                }
                else {
                    break;
                }
            }
            bool field = static_cast<bool>(root.as_any<Self>());
            if (auto ref = root.as_any<Reference>()) {
                auto* res = tables.table<Resolution>().get(ref.ref(a)->name);
                field = res && res->target.as_any<Field>();
            }
            if (field) {
                bad = n;
            }
            return !bad;
        });
        return bad;
    }

    // fn encode が encode する値の field に代入するか。encode は値を変えない: 代入すると、
    // 書く関数と大きさを数える関数を呼ぶたびに値が変わる (大きさを数えた後の encode が
    // 違うバイトを出す)。
    inline expected<void> check_custom_encode(Arena& a, SideTables& tables, Node<Function> custom_encode) {
        if (auto bad = assigns_own_field(a, tables, custom_encode.ref(a)->body)) {
            return unexpect_loc_error(bad, "fn encode assigns to a field of the value being encoded");
        }
        return {};
    }

    // format のメソッドか: format の中の fn で、手書きの encode / decode でないもの。
    inline Node<Format> method_owner(Arena& a, SideTables& tables, Node<Function> fn) {
        auto owner = fn ? fn.ref(a)->belong.as_any<Format>() : Node<Format>{};
        if (!owner) {
            return nullref;
        }
        if (auto* st = tables.table<FormatState>().get(owner); st && (st->decode_custom == fn || st->encode_custom == fn)) {
            return nullref;
        }
        return owner;
    }

    // メソッドの呼び出し。`x.m()` なら base が x、format の中の裸の `m()` なら base は空。
    // 解決先は bind の Resolution のとおり (宣言より前で呼んでいても同じ)。
    struct MethodCall {
        Node<Function> fn;
        Node<Format> owner;
        Node<Expr> base;
    };

    inline std::optional<MethodCall> callee_method(Arena& a, SideTables& tables, Node<Call> c) {
        auto callee = strip_paren(a, c.ref(a)->callee);
        Node<Expr> base;
        const Resolution* res = nullptr;
        if (auto ref = callee.as_any<Reference>()) {
            res = tables.table<Resolution>().get(ref.ref(a)->name);
        }
        else if (auto m = callee.as_any<MemberAccess>()) {
            res = tables.table<Resolution>().get(m.ref(a)->member);
            base = m.ref(a)->base;
        }
        auto fn = res ? res->target.as_any<Function>() : Node<Function>{};
        auto owner = method_owner(a, tables, fn);
        if (!owner) {
            return std::nullopt;
        }
        return MethodCall{fn, owner, base};
    }

    // メソッドとして綴れるか。check_plain_function の条件に加えて、値を読むだけであること
    // (field に代入すると、呼ぶたびに値が変わる)。
    inline expected<void> check_method(Arena& a, SideTables& tables, Node<Function> fn, bool format_parameters = false) {
        if (auto bad = assigns_own_field(a, tables, fn.ref(a)->body)) {
            return unexpect_loc_error(bad, "method {} assigns to a field", name_of(a, fn));
        }
        return check_plain_function(a, tables, fn, format_parameters);
    }

}  // namespace brgen::nast::backend
