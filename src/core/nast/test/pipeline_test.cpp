/*license*/
// 解析と lowering と条件式が、testdata の .bgn に対して期待どおりに動くか。
//
// **期待値はファイルに置かず、ここに書く。** 綴りを golden ファイルに落とすと
// 更新の手間が本体より大きくなり、意図した変更と壊れた変更が同じ diff に
// 見える。ここでは「この式はこう綴られるはず」を assert として直に書く。
//
// nast_test (node/ の意味論) と往復試験 (parse -> wire/unparse -> 復元) の
// 間が空いていたので、その間を埋める: bind の結果、lowering の結果、
// query の条件式。
//
//   nast_pipeline_test <testdata ディレクトリ>
#include "../bind/pipeline.h"
#include "../lowering/available.hpp"
#include "../lowering/bit_group.hpp"
#include "../lowering/enum_defined.hpp"
#include "../lowering/field_io.hpp"
#include "../lowering/implicit_int.hpp"
#include "../lowering/self_ref.hpp"
#include "../node/build.h"
#include "../node/console.h"
#include "../node/traverse.h"
#include "../node/util.h"
#include "../parse/unparse.h"
#include "../query/filter.hpp"
#include "../query/session.hpp"

#include <filesystem>
#include <optional>
#include <set>
#include <string>
#include <vector>

using namespace brgen::nast;

namespace {

    int failures = 0;

    void check(bool ok, const std::string& what) {
        print_line("  [{}] {}", ok ? "ok" : "NG", what);
        if (!ok) {
            failures++;
        }
    }

    void check_eq(const std::string& got, const std::string& want, const std::string& what) {
        check(got == want, what);
        if (got != want) {
            print_line("      期待 {}", want);
            print_line("      実際 {}", got);
        }
    }

    // その種のノードを順に。
    template <class T, class F>
    void each(Program& p, F&& fn) {
        each_node<T>(p.arena, [&](Node<T> n) { fn(n); });
    }

    // 名前で field を引く。testdata は小さいので線形で足りる。
    Node<Field> field_named(Program& p, std::string_view name) {
        Node<Field> found;
        each<Field>(p, [&](Node<Field> f) {
            if (!found && name_of(p.arena, f) == name) {
                found = f;
            }
        });
        return found;
    }

    std::string load(Program& p, const std::filesystem::path& dir, const char* name) {
        auto path = (dir / name).generic_string();
        auto r = analyze(p, path);
        if (r != AnalyzeResult::ok) {
            check(false, std::string(name) + " を解析できた");
        }
        return path;
    }

    // ---- bind/receiver ---------------------------------------------------

    void test_receiver(const std::filesystem::path& dir) {
        print_line("bind/receiver (receiver.bgn)");
        Program p;
        load(p, dir, "receiver.bgn");
        auto& a = p.arena;

        // format の field を指す参照だけがレシーバを取る。
        std::size_t with_receiver = 0;
        each<MemberAccess>(p, [&](Node<MemberAccess> ma) {
            if (ma.ref(a)->base.as_any<Self>()) {
                with_receiver++;
            }
        });
        check(with_receiver == 3, std::format("field 参照 3 つにレシーバが付く (実際 {})", with_receiver));

        // local / bound / mode は field ではないので裸のまま。
        for (auto name : {"local", "bound", "mode"}) {
            bool bare = false;
            each<Reference>(p, [&](Node<Reference> r) {
                if (ident_text(a, r.ref(a)->name) == name) {
                    bare = true;
                }
            });
            check(bare, std::string(name) + " は裸の参照のまま");
        }

        // 綴りは既定では原文どおり、self を頼めばレシーバも出る。
        auto fmt = field_named(p, "k").ref(a)->belong.as_any<Format>();
        auto plain = unparse_node(a, fmt);
        auto shown = unparse_node(a, fmt, UnparseOption{.explicit_self = true});
        check(plain.find("if k == 1:") != std::string::npos, "既定の綴りはレシーバを出さない");
        check(shown.find("if self.k == 1:") != std::string::npos, "explicit_self でレシーバが出る");
    }

    // ---- self キーワード -------------------------------------------------

    void test_self_keyword(const std::filesystem::path& dir) {
        print_line("parse/self (self_keyword.bgn)");
        Program p;
        load(p, dir, "self_keyword.bgn");
        auto& a = p.arena;

        // 原文の self は 2 つ、どちらも format の field を指す。
        std::size_t explicit_self = 0;
        std::size_t to_field = 0;
        each<MemberAccess>(p, [&](Node<MemberAccess> ma) {
            auto self = ma.ref(a)->base.as_any<Self>();
            if (!self || !self.ref(a)->is_explicit) {
                return;
            }
            explicit_self++;
            if (auto* r = p.tables.table<Resolution>().get(ma.ref(a)->member);
                r && r->target.as_any<Field>()) {
                to_field++;
            }
        });
        check(explicit_self == 2, std::format("self.len が 2 つ (実際 {})", explicit_self));
        check(to_field == 2, "self.x は field に解決する (同名の local には隠されない)");

        // 同名の local は VariableDefinition のまま。
        bool local_is_var = false;
        each<Reference>(p, [&](Node<Reference> r) {
            if (ident_text(a, r.ref(a)->name) != "len") {
                return;
            }
            if (auto* res = p.tables.table<Resolution>().get(r.ref(a)->name);
                res && res->target.as_any<VariableDefinition>()) {
                local_is_var = true;
            }
        });
        check(local_is_var, "裸の len は local を指す");
    }

    // ---- lowering --------------------------------------------------------

    void test_available(const std::filesystem::path& dir) {
        print_line("lowering/available (available.bgn)");
        Program p;
        load(p, dir, "available.bgn");
        auto& a = p.arena;
        lowering::Context c{a, p.tables};

        std::map<std::string, std::string> got;
        each<Available>(p, [&](Node<Available> av) {
            auto e = lowering::lower_available(c, av);
            got[unparse_node(a, av)] = e ? unparse_node(a, *e) : "(組めない)";
        });

        check_eq(got["available(value)"],
                 "(kind == 1) || (kind == 2)",
                 "裸の available は分岐の条件の畳み込み");
        check_eq(got["available(value,u16)"],
                 "!(kind == 1) && (kind == 2)",
                 "型を訊く形は候補の型で分ける");
        check_eq(got["available(c)"],
                 "(a == 1) && (b == 2)",
                 "入れ子の分岐は掛け合わせる");
        // 修飾された target は WithReceiver で包み、綴りは base 側に載る。
        check_eq(got["available(opt.value)"],
                 "(opt.kind == 1) || (opt.kind == 2)",
                 "修飾された target はレシーバを載せ替える");
        check_eq(got["available(v,One)"], "kind == 1", "format の名前で訊く");
        check_eq(got["available(v,Two)"], "!(kind == 1) && (kind == 2)", "中身が同じ format は別の型");
        check_eq(got["available(v,Mark)"], "!(kind == 1) && (!(kind == 2) && (kind == 3))", "enum の名前で訊く");
        check_eq(got["available(v,u8)"], "!(kind == 1) && (!(kind == 2) && (!(kind == 3) && (kind == 4)))", "enum は下地の型とは別の型");
    }

    void test_enum_defined(const std::filesystem::path& dir) {
        print_line("lowering/enum_defined (enum_defined.bgn)");
        Program p;
        load(p, dir, "enum_defined.bgn");
        auto& a = p.arena;
        lowering::Context c{a, p.tables};

        std::string got;
        each<MemberAccess>(p, [&](Node<MemberAccess> ma) {
            if (auto e = lowering::lower_enum_is_defined(c, ma)) {
                got = unparse_node(a, e);
            }
        });
        check_eq(got, "((kind == Kind.A) || (kind == Kind.B)) || (kind == Kind.C)",
                 "is_defined は各メンバとの比較の連鎖");
    }

    void test_field_io(const std::filesystem::path& dir) {
        print_line("lowering/field_io (available.bgn)");
        Program p;
        load(p, dir, "available.bgn");
        auto& a = p.arena;
        lowering::Context c{a, p.tables};

        // u16 の field を 1 つ取り、読み書きの綴りを見る。
        Node<Field> u16;
        each<Field>(p, [&](Node<Field> f) {
            auto t = strip_wrappers(a, f.ref(a)->type).as_any<IntType>();
            if (!u16 && t && t.ref(a)->bit_size == 16) {
                u16 = f;
            }
        });
        check(bool(u16), "u16 の field がある");
        if (!u16) {
            return;
        }
        Builder b{a, u16.ref(a).loc()};
        auto buf = b.ref("buf");
        auto off = b.ref("o");
        auto target = lowering::field_ref(c, u16);
        auto dec = lowering::lower_field_decode(c, u16, target, buf, off);
        check(bool(dec), "decode が組める");
        if (dec) {
            check_eq(unparse_node(a, dec.ref(a)->statements[0]),
                     "value = (u16(buf[o]) << 8) | u16(buf[o + 1])",
                     "u16 はバイトから合成する");
        }
    }

    // ビット群の切り方 (閉じ方) と、組んだ読み書きの綴り。
    void test_bit_group(const std::filesystem::path& dir) {
        print_line("lowering/bit_group (bit_group.bgn)");
        Program p;
        load(p, dir, "bit_group.bgn");
        auto& a = p.arena;
        lowering::Context c{a, p.tables};
        using Close = lowering::BitGroup::Close;

        // format の名前で、その Body の群を引く。
        auto groups_of = [&](std::string_view name) {
            std::vector<lowering::BitGroup> r;
            each<Format>(p, [&](Node<Format> f) {
                if (name_of(a, f) == name) {
                    r = lowering::bit_groups(c, f.ref(a)->body);
                }
            });
            return r;
        };
        auto lines_of = [&](Node<Body> body) {
            std::vector<std::string> lines;
            if (body) {
                for (auto& st : body.ref(a)->statements) {
                    lines.push_back(unparse_node(a, st));
                }
            }
            return lines;
        };
        struct Built {
            std::vector<std::string> dec, enc;
            std::string why;
        };
        auto build = [&](const lowering::BitGroup& g) {
            std::vector<Node<Expr>> targets;
            for (auto f : g.fields) {
                targets.push_back(lowering::field_ref(c, f));
            }
            Builder b{a, g.fields.front().ref(a).loc()};
            Built r;
            r.dec = lines_of(lowering::lower_bit_group_decode(c, g, targets, b.ref("buf"), b.ref("o")));
            r.enc = lines_of(lowering::lower_bit_group_encode(c, g, targets, b.ref("buf"), b.ref("o")));
            auto why = lowering::bit_group_refusal(c, g);
            r.why = why ? why : "";
            return r;
        };
        auto bits_name = [&](const lowering::BitGroup& g) {
            return derived_name("bits", g.fields.front());
        };

        {
            auto gs = groups_of("OneByte");
            check(gs.size() == 1 && gs[0].close == Close::flat && gs[0].bits == 8, "OneByte: 8 bit の平らな群 1 つ");
            if (gs.size() == 1) {
                auto r = build(gs[0]);
                auto v = bits_name(gs[0]);
                check(r.dec.size() == 5 && r.enc.size() == 3, "OneByte: decode 5 行 / encode 3 行");
                if (r.dec.size() == 5) {
                    check_eq(r.dec[0], v + " := u8(buf[o])", "1 バイトはそのまま読む");
                    check_eq(r.dec[1], std::format("kind = <Nib>(({} >> 4) & 15)", v), "先頭の field が上位、enum へは cast");
                    check_eq(r.dec[3], "reserved == 0", "期待値の検査は読んだ直後");
                    check_eq(r.dec[4], std::format("flag = <u1>({} & 1)", v), "最下位はシフトしない");
                }
                if (r.enc.size() == 3) {
                    check_eq(r.enc[0], "reserved == 0", "期待値の検査は書く前");
                    check_eq(r.enc[2], std::format("buf[o] = u8({})", v), "まとめた値を 1 度だけ書く");
                }
            }
        }
        {
            auto gs = groups_of("Straddle");
            check(gs.size() == 1 && gs[0].fields.size() == 3 && gs[0].bits == 16, "Straddle: バイト幅の field を挟んで 16 bit");
            if (gs.size() == 1) {
                auto r = build(gs[0]);
                if (r.dec.size() == 4) {
                    check_eq(r.dec[2], std::format("mid = <u8>(({} >> 4) & 255)", bits_name(gs[0])), "挟まった u8 も切り出す");
                }
                else {
                    check(false, "Straddle: decode 4 行");
                }
            }
        }
        {
            auto gs = groups_of("Exactly64");
            check(gs.size() == 1 && gs[0].bits == 64, "Exactly64: 64 bit");
            if (gs.size() == 1) {
                auto r = build(gs[0]);
                check_eq(r.why, "", "64 bit ちょうどは組める");
                if (r.dec.size() == 3) {
                    auto v = bits_name(gs[0]);
                    check_eq(r.dec[1], std::format("top = <u1>(({} >> 63) & 1)", v), "最上位ビット");
                    check_eq(r.dec[2], std::format("rest = <u63>({} & 9223372036854775807)", v), "63 bit の mask");
                }
                else {
                    check(false, "Exactly64: decode 3 行");
                }
            }
        }
        {
            auto gs = groups_of("Over64");
            check(gs.size() == 1 && gs[0].bits == 72, "Over64: 72 bit の群");
            if (gs.size() == 1) {
                auto r = build(gs[0]);
                check_eq(r.why, "group is wider than 64 bits", "Over64 は組めない");
                check(r.dec.empty() && r.enc.empty(), "Over64: 何も組まない");
            }
        }
        {
            auto gs = groups_of("Signed");
            check(gs.size() == 1 && gs[0].close == Close::flat, "Signed: 平らな群");
            if (gs.size() == 1) {
                auto r = build(gs[0]);
                auto v = bits_name(gs[0]);
                check_eq(r.why, "", "符号つきは組める");
                check(r.dec.size() == 3 && r.enc.size() == 2, "Signed: decode 3 行 / encode 2 行");
                if (r.dec.size() == 3) {
                    check_eq(r.dec[1], std::format("s = <i4>(((({} >> 4) & 15) ^ 8) - 8)", v), "切り出してから符号拡張する");
                    check_eq(r.dec[2], std::format("u = <u4>({} & 15)", v), "符号なしは今までどおり");
                }
                if (r.enc.size() == 2) {
                    check_eq(r.enc[0], std::format("{} := ((u8(s) & 15) << 4) | (u8(u) & 15)", v), "書く側は mask で上位を落とす");
                }
            }
        }
        {
            auto gs = groups_of("BitArray");
            check(gs.size() == 2 && gs[0].bits == 8 && gs[0].fields.size() == 2 && gs[1].bits == 8, "BitArray: a と xs の群、whole だけの群");
            if (gs.size() == 2) {
                auto r = build(gs[0]);
                auto v = bits_name(gs[0]);
                check_eq(r.why, "", "定数個の bit の配列は組める");
                check(r.dec.size() == 5, "BitArray: 値の定義 + a + xs の 3 要素");
                if (r.dec.size() == 5) {
                    check_eq(r.dec[2], std::format("xs[0] = <u2>(({} >> 4) & 3)", v), "先頭の要素が上位");
                    check_eq(r.dec[4], std::format("xs[2] = <u2>({} & 3)", v), "最後の要素が下位");
                }
            }
        }
        {
            auto gs = groups_of("SignedLittle");
            check(gs.size() == 1 && gs[0].close == Close::flat && gs[0].bits == 32, "SignedLittle: 32 bit の平らな群");
            if (gs.size() == 1) {
                auto r = build(gs[0]);
                if (r.dec.size() == 3) {
                    check_eq(r.dec[2],
                             std::format("offset = <i30>(((({} >> 2) & 1073741823) ^ 536870912) - 536870912)", bits_name(gs[0])),
                             "i30 の符号ビットは 1 << 29");
                }
                else {
                    check(false, "SignedLittle: decode 3 行");
                }
            }
        }
        {
            auto gs = groups_of("SignedExpected");
            check(gs.size() == 1, "SignedExpected: 群 1 つ");
            if (gs.size() == 1) {
                // 名前の無い field は書き先を持たない (null)。
                std::vector<Node<Expr>> targets{nullref, lowering::field_ref(c, gs[0].fields[1])};
                Builder b{a, gs[0].fields[0].ref(a).loc()};
                auto enc = lines_of(lowering::lower_bit_group_encode(c, gs[0], targets, b.ref("buf"), b.ref("o")));
                auto value = derived_name("value", gs[0].fields[0]);
                check(enc.size() == 3, "SignedExpected: encode 3 行");
                if (enc.size() == 3) {
                    check_eq(enc[0], value + " := <i4>(-1)", "負の期待値は field の型を経由する");
                    check_eq(enc[1], std::format("{} := ((u8({}) & 15) << 4) | (u8(u) & 15)", bits_name(gs[0]), value),
                             "その値を mask して重ねる");
                }
            }
        }
        {
            auto gs = groups_of("Branch");
            check(gs.size() == 1 && gs[0].close == Close::branch && gs[0].bits == 2, "Branch: branch before the group closes");
            if (gs.size() == 1) {
                check_eq(build(gs[0]).why, "group does not close within its body", "分岐で閉じない群は組めない");
            }
            // Branch の Body にある If の腕だけを見る (他の format にも If がある)。
            std::size_t arm_end = 0;
            each<Format>(p, [&](Node<Format> f) {
                if (name_of(a, f) != "Branch") {
                    return;
                }
                for (auto& st : f.ref(a)->body.ref(a)->statements) {
                    auto n = st.as_any<If>();
                    if (!n) {
                        continue;
                    }
                    for (auto& blk : n.ref(a)->blocks) {
                        for (auto& g : lowering::bit_groups(c, blk.ref(a)->body)) {
                            arm_end += g.close == Close::body_end;
                        }
                    }
                }
            });
            check(arm_end == 2, "Branch: 腕は 2 つとも閉じる前に Body が終わる");
        }
        {
            auto gs = groups_of("Half");
            check(gs.size() == 1 && gs[0].close == Close::body_end && gs[0].bits == 4, "Half: 閉じる前に format が終わる");
        }
        {
            auto gs = groups_of("Little");
            check(gs.size() == 2, "Little: 群が 2 つ");
            if (gs.size() == 2) {
                auto one = build(gs[0]);
                check_eq(one.why, "", "リトルの 1 バイトは組める");
                if (one.dec.size() == 3) {
                    auto v = bits_name(gs[0]);
                    check_eq(one.dec[1], std::format("a = <u4>({} & 15)", v), "リトルは先頭の field が下位");
                    check_eq(one.dec[2], std::format("b = <u4>(({} >> 4) & 15)", v), "2 つ目はその上");
                }
                else {
                    check(false, "Little 1 バイト: decode 3 行");
                }
                auto two = build(gs[1]);
                check_eq(two.why, "", "リトルの 2 バイトは対角 (LE×LSB) なので組める");
                if (two.dec.size() == 3) {
                    auto v = bits_name(gs[1]);
                    check_eq(two.dec[0], std::format("{} := (u16(buf[o + 1]) << 8) | u16(buf[o])", v), "整数はリトルで読む (上位は後ろのバイト)");
                    check_eq(two.dec[1], std::format("c = <u4>({} & 15)", v), "先頭が下位");
                    check_eq(two.dec[2], std::format("d = <u12>(({} >> 4) & 4095)", v), "12 bit はその上");
                }
                else {
                    check(false, "Little 2 バイト: decode 3 行");
                }
            }
        }
        {
            auto gs = groups_of("BigLsb");
            check(gs.size() == 2, "BigLsb: 群が 2 つ");
            if (gs.size() == 2) {
                auto one = build(gs[0]);
                check_eq(one.why, "", "1 バイトは bit_order だけで決まる");
                if (one.dec.size() == 3) {
                    check_eq(one.dec[1], std::format("a = <u2>({} & 3)", bits_name(gs[0])), "lsb なら先頭が下位");
                }
                else {
                    check(false, "BigLsb 1 バイト: decode 3 行");
                }
                auto two = build(gs[1]);
                check_eq(two.why, "", "BE×LSB の 2 バイトは下から読む");
                if (two.dec.size() == 3) {
                    check_eq(two.dec[1], std::format("c = <u4>({} & 15)", bits_name(gs[1])), "BE×LSB も先頭が下位");
                }
                else {
                    check(false, "BigLsb 2 バイト: decode 3 行");
                }
            }
        }
        {
            auto gs = groups_of("LittleMsb");
            check(gs.size() == 1, "LittleMsb: 群が 1 つ");
            if (gs.size() == 1) {
                check_eq(build(gs[0]).why, "a group of several bytes in msb order needs big endian", "LE×MSB の 2 バイトは組めない");
            }
        }
        {
            auto gs = groups_of("NativeOneByte");
            check(gs.size() == 1, "NativeOneByte: 群が 1 つ");
            if (gs.size() == 1) {
                auto r = build(gs[0]);
                check_eq(r.why, "", "1 バイトなら target のバイト順に従う bit 順も組める");
                check(r.dec.size() == 1 && r.dec[0].starts_with("if ") && r.enc.size() == 1 && r.enc[0].starts_with("if "),
                      "NativeOneByte: 読み書きは IsLittleEndian の if 1 つ");
                const char* why = nullptr;
                auto shape = lowering::bit_group_shape(c, gs[0], &why);
                check(shape && shape->follows_byte_order, "NativeOneByte: shape は bit 順が決まらないことを示す");
            }
            auto two = groups_of("NativeTwoBytes");
            check(two.size() == 1 && build(two[0]).why == "multi-byte group whose byte order is decided at run time or by the target",
                  "NativeTwoBytes: 2 バイトは組めない");
        }
        {
            auto gs = groups_of("DynamicBitOrder");
            check(gs.size() == 1, "DynamicBitOrder: 群が 1 つ");
            if (gs.size() == 1) {
                check_eq(build(gs[0]).why, "bit_order is decided at run time", "実行時の bit_order は組めない");
            }
        }
    }

    // 分岐を跨ぐ群。経路で調べて、位置が静的なものを組む。
    void test_routed_bit_group(const std::filesystem::path& dir) {
        print_line("lowering/bit_group の分岐を跨ぐ群 (bit_group.bgn)");
        Program p;
        load(p, dir, "bit_group.bgn");
        auto& a = p.arena;
        lowering::Context c{a, p.tables};

        // format の Body と、その最初の field の位置。
        auto routed = [&](std::string_view name, std::string& why) -> std::optional<lowering::RoutedBitGroup> {
            Node<Body> body;
            each<Format>(p, [&](Node<Format> f) {
                if (name_of(a, f) == name) {
                    body = f.ref(a)->body;
                }
            });
            if (!body) {
                why = "format が無い";
                return std::nullopt;
            }
            auto& stmts = body.ref(a)->statements;
            std::size_t start = 0;
            while (start < stmts.size() && !stmts[start].as<Field>()) {
                start++;
            }
            const char* w = nullptr;
            auto g = lowering::routed_bit_group(c, body, start, &w);
            why = w ? w : "";
            return g;
        };
        auto text = [&](Node<Body> body) {
            std::vector<std::string> lines;
            if (body) {
                for (auto& st : body.ref(a)->statements) {
                    lines.push_back(unparse_node(a, st));
                }
            }
            return lines;
        };
        auto field_at = [&](const lowering::RoutedBitGroup& g, std::size_t i) {
            return std::format("{}@{}:{} 読む前 [{},{}) 書いた後 [{},{})", name_of(a, g.fields[i].field), g.fields[i].offset,
                               g.fields[i].bits, g.fields[i].fetch_from, g.fields[i].fetch_to, g.fields[i].flush_from,
                               g.fields[i].flush_to);
        };
        auto lower = [&](const lowering::RoutedBitGroup& g, std::size_t i, bool decode) {
            Builder b{a, g.fields[i].field.ref(a).loc()};
            auto target = lowering::field_ref(c, g.fields[i].field);
            return text(decode ? lowering::lower_routed_bit_decode(c, g, i, target, b.ref("buf"), b.ref("o"))
                               : lowering::lower_routed_bit_encode(c, g, i, target, b.ref("buf"), b.ref("o")));
        };

        std::string why;
        if (auto g = routed("VarIntLike", why)) {
            check(g->fields.size() == 5 && g->max_bytes == 8 && !g->lsb, "VarIntLike: prefix と腕の v 4 つ、最長 8 バイト");
            if (g->fields.size() == 5) {
                check_eq(field_at(*g, 0), "prefix@0:2 読む前 [0,1) 書いた後 [0,0)", "prefix は 1 バイト目を読ませる");
                check_eq(field_at(*g, 4), "v@2:62 読む前 [1,8) 書いた後 [0,8)", "62 bit の腕は残り 7 バイトを読ませる");
                auto dec = lower(*g, 0, true);
                check(dec.size() == 1 && dec[0] == "prefix = <u2>((u8(buf[o]) >> 6) & 3)", "prefix は上位 2 bit");
                auto enc = lower(*g, 2, false);
                check(enc.size() == 3 && enc[1] == "buf[o] = buf[o] | u8(" + derived_name("bits", g->fields[2].field) + " >> 8)",
                      "書く側は 0 で埋めたバイトへ OR で重ねる");
            }
        }
        else {
            check(false, "VarIntLike が組める: " + why);
        }
        if (auto g = routed("ArmThenTail", why)) {
            check(g->fields.size() == 4, "ArmThenTail: flag / x / y / tail");
            if (g->fields.size() == 4) {
                check_eq(field_at(*g, 3), "tail@4:4 読む前 [1,1) 書いた後 [0,1)", "腕から戻った tail は位置 4");
                auto dec = lower(*g, 3, true);
                check(dec.size() == 1 && dec[0] == "tail = <u4>(u8(buf[o]) & 15)", "tail は下位 4 bit");
            }
        }
        else {
            check(false, "ArmThenTail が組める: " + why);
        }
        // 腕に入る経路は tail で閉じ、pad を新しいバイトから読む。入らない経路は pad を群の中で読む。
        check(!routed("NoElse", why) && why == "a path through the branches reads a field of the group again after its end",
              "NoElse: 閉じた後に群の field を読み直す経路がある");
        if (auto g = routed("RouteMerge", why)) {
            check(g->dynamic && g->max_bytes == 2, "RouteMerge: 経路で位置が変わる、最長 2 バイト");
            std::vector<std::string> got;
            for (std::size_t i = 0; i < g->fields.size(); i++) {
                got.push_back(field_at(*g, i));
            }
            std::vector<std::string> want = {
                "sel@0:4 読む前 [0,1) 書いた後 [0,0)",
                "a@4:2 読む前 [1,1) 書いた後 [0,0)",
                "b@4:10 読む前 [1,2) 書いた後 [0,1)",
                "t@6:2 読む前 [1,1) 書いた後 [0,1)",
                "t@14:2 読む前 [2,2) 書いた後 [1,2)",
            };
            check(got == want, "RouteMerge: t は位置ごとに 2 つ載る (6 と 14)。c は閉じた後で群に入らない");
        }
        else {
            check(false, "RouteMerge が組める: " + why);
        }
        {
            // 入出力に触れる定義は群を閉じる。触れないものは通す。
            auto closes = [&](std::string_view name) {
                std::vector<lowering::BitGroup::Close> r;
                each<Format>(p, [&](Node<Format> f) {
                    if (name_of(a, f) == name) {
                        for (auto& g : lowering::bit_groups(c, f.ref(a)->body)) {
                            r.push_back(g.close);
                        }
                    }
                });
                return r;
            };
            using Close = lowering::BitGroup::Close;
            auto io = closes("IoInBetween");
            check(io.size() == 2 && io[0] == Close::other_statement, "IoInBetween: input.get() の定義で群が閉じる");
            auto pure = closes("PureInBetween");
            check(pure.size() == 1 && pure[0] == Close::flat, "PureInBetween: 入力に触れない定義は群を閉じない");
        }
        {
            // ループの Body から始まる群。break の経路は閉じない。
            Node<Body> loop_body;
            each<Loop>(p, [&](Node<Loop> l) {
                auto& st = l.ref(a)->body.ref(a)->statements;
                if (!st.empty() && st[0].as<Field>() && name_of(a, st[0]) == "a") {
                    loop_body = l.ref(a)->body;
                }
            });
            check(bool(loop_body), "BreakInside: ループの Body がある");
            if (loop_body) {
                auto routes = lowering::bit_routes(c, loop_body, 0);
                std::size_t open = 0;
                for (auto& r : routes) {
                    open += r.end != lowering::BitRoute::End::closed;
                }
                check(routes.size() == 2 && open == 1, "BreakInside: break の経路だけ閉じない");
                const char* w = nullptr;
                check(!lowering::routed_bit_group(c, loop_body, 0, &w) && w && std::string(w) == "a path through the branches does not end on a byte boundary",
                      "BreakInside: 群ごと断る");
            }
        }
        if (auto g = routed("RoutedLittle", why)) {
            check(g->lsb, "RoutedLittle: lsb から");
            if (g->fields.size() == 3) {
                auto dec = lower(*g, 2, true);
                check(dec.size() == 1 && dec[0] == "b = <u12>((((u16(buf[o + 1]) << 8) | u16(buf[o])) >> 4) & 4095)",
                      "lsb の 2 バイトはリトルで読み、先頭の 4 bit の上から切る");
            }
            else {
                check(false, "RoutedLittle: sel / a / b");
            }
        }
        else {
            check(false, "RoutedLittle が組める: " + why);
        }
        if (auto g = routed("RoutedSigned", why)) {
            check(g->fields.size() == 3, "RoutedSigned: sel / a / b");
            if (g->fields.size() == 3) {
                auto dec = lower(*g, 1, true);
                check(dec.size() == 1, "RoutedSigned: a の decode 1 行");
                if (dec.size() == 1) {
                    check_eq(dec[0], "a = <i4>(((u8(buf[o]) & 15) ^ 8) - 8)", "routed の i4 も符号拡張する");
                }
                dec = lower(*g, 2, true);
                check(dec.size() == 1, "RoutedSigned: b の decode 1 行");
                if (dec.size() == 1) {
                    check_eq(dec[0], "b = <i12>(((((u16(buf[o]) << 8) | u16(buf[o + 1])) & 4095) ^ 2048) - 2048)",
                             "routed の i12 も符号拡張する");
                }
            }
        }
        else {
            check(false, "RoutedSigned が組める: " + why);
        }
    }

    // ---- bind/typer: 型の無いリテラルで定義した名前 -----------------------

    // 型の綴り (u8 / u16 / bool)。それ以外は種類名。
    std::string int_type_text(Arena& a, Node<Type> t) {
        if (!t) {
            return "(なし)";
        }
        t = strip_wrappers(a, t);
        if (auto it = t.as_any<IntType>()) {
            return std::format("{}{}", it.ref(a)->is_signed ? "i" : "u", it.ref(a)->bit_size);
        }
        if (t.as_any<BoolType>()) {
            return "bool";
        }
        return std::string(to_string(t.type()));
    }

    void test_literal_local(const std::filesystem::path& dir) {
        print_line("bind/typer 型の無いリテラルの定義 (literal_local.bgn)");
        Program p;
        load(p, dir, "literal_local.bgn");
        auto& a = p.arena;

        // `use_x := x` の右辺 (x の参照) の型。
        std::map<std::string, std::string> got;
        each<VariableDefinition>(p, [&](Node<VariableDefinition> vd) {
            auto name = std::string(ident_text(a, vd.ref(a)->name));
            if (!name.starts_with("use_")) {
                return;
            }
            auto v = vd.ref(a)->value;
            got[name.substr(4)] = int_type_text(a, v ? v.ref(a)->type : Node<Type>{});
        });

        // 期待は元の typing (src/core/middle/typing.cpp) の規則:
        // define_assign / const_assign / in_assign は int_literal_to_int_type
        // (:272 / :279 / :291) で、値が収まる最小のバイト境界幅の符号なし整数。
        check_eq(got["v0"], "u8", "x := 0 は u8");
        check_eq(got["v255"], "u8", "x := 255 は u8");
        check_eq(got["v256"], "u16", "x := 256 は u16");
        check_eq(got["v65535"], "u16", "x := 65535 は u16");
        check_eq(got["v65536"], "u32", "x := 65536 は u32");
        check_eq(got["vmax"], "u64", "x := 0xffffffffffffffff は u64");
        // 負のリテラルは、値が収まる最小の幅の符号付き (元の typing とは違う)。
        check_eq(got["vneg"], "i8", "x := -1 は符号付き (i8)");
        // リテラル同士の演算は両辺をそれぞれの幅にして広い方 (typing.cpp:144)。
        // 1 << 8 は 1 と 8 がどちらも u8 なので u8 (値は収まらない)。
        check_eq(got["vshift"], "u8", "x := 1 << 8 は u8");
        check_eq(got["vbool"], "bool", "x := true は bool");
        // 文字リテラルは符号点の幅 (typing.cpp:1533)。
        check_eq(got["vchar"], "u8", "x := 'a' は u8");
        check_eq(got["c70000"], "u32", "x ::= 70000 は u32");
        check_eq(got["i"], "u16", "for i in 300 の i は u16");
    }

    // ---- lowering/implicit_int ---------------------------------------------

    void test_implicit_int(const std::filesystem::path& dir) {
        print_line("lowering/implicit_int (implicit_int.bgn)");
        Program p;
        load(p, dir, "implicit_int.bgn");
        auto& a = p.arena;
        lowering::Context c{a, p.tables};
        for (auto& m : p.modules) {
            lowering::pick_implicit_ints(c, m);
        }
        auto length_of = [&](std::string_view field) {
            auto f = field_named(p, field);
            auto arr = f ? strip_wrappers(a, f.ref(a)->type).as_any<ArrayType>() : Node<ArrayType>{};
            return arr ? arr.ref(a)->length : Node<Expr>{};
        };
        auto lowered = [&](Node<Expr> e) -> std::string {
            auto* got = e ? p.tables.table<LoweredImplicitInt>().get(e) : nullptr;
            return got ? unparse_node(a, got->expr) : "(なし)";
        };
        check_eq(lowered(length_of("by_one")), "one.u64()", "候補が 1 つならそれ");
        // 長さは欲しい型が無い。整数を返す候補が 2 つで決まらないので拾わない。
        check_eq(lowered(length_of("by_two")), "(なし)", "候補が 2 つで欲しい型が無ければ拾わない");
        std::string why;
        lowering::lower_implicit_int(c, length_of("by_two"), nullref, &why);
        check(why.find("2 cast methods") != std::string::npos, "拾わない理由に候補の数が出る (" + why + ")");
        // 名前と戻り値の幅が合わない fn は cast method ではない (元の is_cast)。
        check_eq(lowered(length_of("by_nc")), "(なし)", "名前と戻り値の型が違う fn は候補にならない");
        // 比較は拾わない (元の front end が型の誤りとして拒否する形)。
        std::string cmp;
        each<Binary>(p, [&](Node<Binary> b) {
            if (b.ref(a)->op == BinaryOp::equal) {
                cmp = lowered(b.ref(a)->left);
            }
        });
        check_eq(cmp, "(なし)", "整数との比較は拾わない");
    }

    // input.align: 揃える単位と、それを使う format が位置を要ること。
    void test_align(const std::filesystem::path& dir) {
        print_line("input.align (align.bgn)");
        Program p;
        load(p, dir, "align.bgn");
        auto& a = p.arena;
        lowering::Context c{a, p.tables};

        // `単位` か `理由`。引数の無い field は空。
        auto align_of = [&](std::string_view format, std::size_t index) {
            std::string out = "?";
            each<Format>(p, [&](Node<Format> f) {
                if (name_of(a, f) != format) {
                    return;
                }
                auto fld = f.ref(a)->body.ref(a)->statements[index].as_any<Field>();
                if (!fld) {
                    return;
                }
                const char* why = nullptr;
                auto unit = lowering::align_bytes(c, fld, &why);
                out = unit ? std::to_string(*unit) : why ? why : "";
            });
            return out;
        };
        check_eq(align_of("Tail", 0), "", "align の無い field は空で、理由も無い");
        check_eq(align_of("Tail", 1), "4", "32 bit は 4 バイト単位");
        check_eq(align_of("Unnamed", 1), "3", "24 bit は 3 バイト単位");
        check_eq(align_of("InSubrange", 1), "", "input = の引数は align ではない");
        check_eq(align_of("BitPadding", 1), "input.align on a field that is not an array of u8", "[..]u1 は断る");
        check_eq(align_of("FixedLength", 1), "input.align on an array whose length is not `..`", "長さつきは断る");
        check_eq(align_of("NotByteUnit", 1), "input.align is not a constant multiple of 8", "8 の倍数でないものは断る");
        check_eq(align_of("RuntimeUnit", 1), "input.align is not a constant multiple of 8", "定数でないものは断る");
        check_eq(align_of("WithExpected", 1), "input.align with other arguments", "ほかの引数との併用は断る");

        // decode / encode が位置を要るか。
        auto offset_of = [&](std::string_view format) {
            std::string out = "?";
            each<Format>(p, [&](Node<Format> f) {
                if (name_of(a, f) == format) {
                    auto* req = p.tables.table<Requirements>().get(f);
                    out = !req ? "none" : std::string(req->decode_offset ? "d" : "-") + (req->encode_offset ? "e" : "-");
                }
            });
            return out;
        };
        check_eq(offset_of("Tail"), "de", "align は両方向で位置が要る");
        check_eq(offset_of("Parent"), "de", "入れ子の親へ伝わる");
        check_eq(offset_of("InSubrange"), "de", "subrange 越しでも伝わる");
        check_eq(offset_of("Plain"), "--", "使わない format は要らない");
        check_eq(offset_of("OffsetExpr"), "de", "式の input.offset は両方向 (encode では書いた位置)");

        // 閉じていないビット群の途中の align は対応表が断る。
        auto placed = [&](std::string_view format, std::string_view field) {
            std::string out = "?";
            each<Format>(p, [&](Node<Format> f) {
                if (name_of(a, f) != format) {
                    return;
                }
                auto l = lowering::bit_layout(c, f);
                visit_all(a, f.ref(a)->body, [&](NodeAny n) {
                    if (auto fld = n.as_any<Field>(); fld && name_of(a, fld) == field) {
                        auto* pl = l.find(fld);
                        out = !pl ? "" : pl->kind == lowering::BitPlace::Kind::refused ? "refused" : "group";
                    }
                    return true;
                });
            });
            return out;
        };
        check_eq(placed("Tail", "pad"), "", "バイト境界の align は群に載らない");
        check_eq(placed("InFlatGroup", "pad"), "refused", "平らな群の途中は断る");
        check_eq(placed("InRoutedGroup", "pad"), "refused", "分岐を跨ぐ群の途中は断る");
        check_eq(placed("AfterOpenArm", "pad"), "refused", "閉じない腕の後は断る");
        check_eq(placed("AfterClosedArm", "pad"), "", "腕の中で群が閉じた後は使える");
    }

    // field と群の対応表。
    void test_bit_layout(const std::filesystem::path& dir) {
        print_line("lowering/bit_group の対応表 (bit_group.bgn)");
        Program p;
        load(p, dir, "bit_group.bgn");
        auto& a = p.arena;
        lowering::Context c{a, p.tables};
        using Kind = lowering::BitPlace::Kind;

        // format ごとに「名前:種類(群,一員)」か「名前:理由」を並べる。
        auto layout_of = [&](std::string_view name, bool* complete) {
            std::vector<std::string> out;
            each<Format>(p, [&](Node<Format> f) {
                if (name_of(a, f) != name) {
                    return;
                }
                auto l = lowering::bit_layout(c, f);
                if (complete) {
                    *complete = l.complete();
                }
                visit_all(a, f.ref(a)->body, [&](NodeAny n) {
                    auto fld = n.as_any<Field>();
                    if (!fld) {
                        return true;
                    }
                    auto* pl = l.find(fld);
                    if (!pl) {
                        out.push_back(std::format("{}:-", name_of(a, fld)));
                    }
                    else if (pl->kind == Kind::refused) {
                        out.push_back(std::format("{}:{}", name_of(a, fld), pl->why ? pl->why : "?"));
                    }
                    else {
                        out.push_back(std::format("{}:{}{}.{}", name_of(a, fld), pl->kind == Kind::flat ? "flat" : "routed",
                                                  pl->group, pl->member));
                    }
                    return true;
                });
            });
            std::string joined;
            for (auto& s : out) {
                joined += (joined.empty() ? "" : " ") + s;
            }
            return joined;
        };

        bool complete = false;
        check_eq(layout_of("Straddle", &complete), "hi:flat0.0 mid:flat0.1 lo:flat0.2", "Straddle: 1 つの平らな群");
        check(complete, "Straddle: 全部載る");
        check_eq(layout_of("Signed", &complete), "s:flat0.0 u:flat0.1", "Signed: 1 つの平らな群");
        check(complete, "Signed: 全部載る");
        check_eq(layout_of("RoutedSigned", &complete), "sel:routed0.0 a:routed0.1 b:routed0.2", "RoutedSigned: 分岐を跨ぐ群");
        check(complete, "RoutedSigned: 全部載る");
        // 腕の中の field も、分岐の後の field も、分岐の前で始まった群の一員。
        check_eq(layout_of("ArmThenTail", &complete), "flag:routed0.0 x:routed0.1 y:routed0.2 tail:routed0.3",
                 "ArmThenTail: 腕と分岐の後も 1 つの群");
        check(complete, "ArmThenTail: 全部載る");
        check_eq(layout_of("Wide72", &complete), "a:routed0.0 b:routed0.1 c:-", "Wide72: 64 ビットを超える平らな群は経路 1 本の群");
        check(complete, "Wide72: 全部載る");
        check_eq(layout_of("BitArray", &complete), "a:flat0.0 xs:flat0.1 whole:flat1.0",
                 "BitArray: 配列は群の中では 1 つ。byte 境界に乗る [8]u1 も群になる");
        check(complete, "BitArray: 全部載る");
        // 位置 0:sel 4:a[0] 4:b[0] 5:a[1] 6:xs[0] 8:xs[1] ... の順。xs は 2 つの位置に 5 要素ずつ載る。
        check_eq(layout_of("BitArrayRouted", &complete), "sel:routed0.0 a:routed0.1 b:routed0.2 xs:routed0.4",
                 "BitArrayRouted: 配列は先頭の要素で引く");
        check(complete, "BitArrayRouted: 全部載る");
        check_eq(layout_of("BitArrayTooLong", nullptr), "xs:bit array has more elements than are expanded one by one",
                 "BitArrayTooLong: 上限を超える配列は断る");
        check_eq(layout_of("WideSpan", nullptr),
                 "a:a field spans more than 8 bytes b:a field spans more than 8 bytes c:a field spans more than 8 bytes",
                 "WideSpan: 8 バイトを跨ぐ field があれば組めない");
        check_eq(layout_of("CloseThenTail", nullptr),
                 "prefix:a path through the branches reads a field of the group again after its end v:a path through the branches reads a field of the group again after its end "
                 "tail:a path through the branches reads a field of the group again after its end pad:position unknown: an earlier group across a branch was refused",
                 "CloseThenTail: 腕で閉じた後に tail を読み直す経路があるので組めない");
        check_eq(layout_of("LostAfterOpen", nullptr),
                 "a:statement that reads or writes before the group closes b:position unknown: an earlier group does not close c:position unknown: an earlier group does not close d:position unknown: an earlier group does not close",
                 "LostAfterOpen: 群が閉じないと後ろは (バイト幅でも) 位置が分からない");
        check_eq(layout_of("LostInArm", nullptr),
                 "sel:- a:statement that reads or writes before the group closes b:position unknown: an earlier group does not close tail:position unknown: an earlier group does not close",
                 "LostInArm: 腕で分からなくなった位置は分岐の後へ持ち越す");
        // break の経路が閉じないので、ループの Body の終わりの位置が分からない。
        check_eq(layout_of("BreakInside", nullptr), "a:a path through the branches does not end on a byte boundary b:a path through the branches does not end on a byte boundary",
                 "BreakInside: 群ごと断る");
    }

    // `f :T(期待値)` が読み書きの前後に assert として付くか。読む側は読んで
    // から、書く側は書く前 (lowering/field_io.hpp)。名前つきの引数は組めない。
    void test_field_expected(const std::filesystem::path& dir) {
        print_line("lowering/field_io の期待値 (field_io.bgn)");
        Program p;
        load(p, dir, "field_io.bgn");
        auto& a = p.arena;
        lowering::Context c{a, p.tables};

        auto lower = [&](std::string_view name, bool decode) -> std::vector<std::string> {
            auto f = field_named(p, name);
            if (!f) {
                check(false, std::format("{} がある", name));
                return {};
            }
            Builder b{a, f.ref(a).loc()};
            auto target = lowering::field_ref(c, f);
            auto body = decode ? lowering::lower_field_decode(c, f, target, b.ref("buf"), b.ref("o"))
                               : lowering::lower_field_encode(c, f, target, b.ref("buf"), b.ref("o"));
            std::vector<std::string> lines;
            if (body) {
                for (auto& st : body.ref(a)->statements) {
                    lines.push_back(unparse_node(a, st));
                }
            }
            return lines;
        };

        auto dec = lower("magic", true);
        check_eq(dec.empty() ? "" : dec.back(), "magic == 0xcafe",
                 "読む側は読んだ後に検査する");
        auto enc = lower("magic", false);
        check_eq(enc.empty() ? "" : enc.front(), "magic == 0xcafe",
                 "書く側は書く前に検査する");

        auto tag = lower("tag", true);
        check_eq(tag.empty() ? "" : tag.back(), "tag == Kind.b",
                 "enum の期待値は enum のまま比べる");

        // 配列にスカラの期待値が付いたら、比べるのは要素のほう。
        auto zeros = lower("zeros", true);
        check(zeros.size() == 1, "配列は要素を回す 1 文になる");
        auto loop = zeros.empty() ? std::string() : zeros.front();
        check(loop.find("] == 0") != std::string::npos, "検査は要素ごとに入る");
        check(loop.find("zeros == 0") == std::string::npos, "配列そのものとは比べない");

        check(lower("body", true).empty(), "名前つきの引数が付いた field は組めない");
        check(!lower("len", true).empty(), "引数の無い field はそのまま組める");
    }

    // ---- query -----------------------------------------------------------

    void test_query(const std::filesystem::path& dir) {
        print_line("query (self_keyword.bgn)");
        Program p;
        load(p, dir, "self_keyword.bgn");
        query::Session s{p};

        auto count = [&](const char* text, std::optional<NodeType> kind) -> std::size_t {
            std::string err;
            auto f = query::parse_filter(text, err);
            if (!f) {
                check(false, std::string("条件式が読める: ") + text + " (" + err + ")");
                return 0;
            }
            return s.select(kind, f).size();
        };

        check(count("base.$kind == Self", NodeType::MemberAccess) == 2,
              "$kind でノード種を比べられる");
        check(count("$line == 9 and $kind == Ident", std::nullopt) == 2,
              "擬似フィールドは Any にも効く");
        // 実フィールドとしての kind は Ident に無いので当たらない (前は擬似に
        // 落ちて全件当たっていた)。
        check(count("kind == Ident", std::nullopt) == 0,
              "印の無い名前は木のフィールドだけを引く");
        check(count("name.identifier == \"len\"", NodeType::Field) == 1,
              "文字列は引用符ありでも比べられる");
        // self.len の 2 つ。宣言側の Ident は表に載らない。
        check(count("@Resolution.target.$kind == Field", NodeType::Ident) == 2,
              "side table を辿れる");

        std::string err;
        check(!query::parse_filter("$", err) && !err.empty(), "壊れた条件式は理由つきで落ちる");
    }

    // ---- 解析の全体像 ----------------------------------------------------

    void test_corpus(const std::filesystem::path& dir) {
        print_line("解析 (testdata 全部)");
        std::size_t files = 0;
        std::size_t untyped = 0;
        std::size_t unresolved = 0;
        for (auto& entry : std::filesystem::directory_iterator(dir)) {
            if (entry.path().extension() != ".bgn") {
                continue;
            }
            Program p;
            if (analyze(p, entry.path().generic_string()) != AnalyzeResult::ok) {
                check(false, entry.path().filename().generic_string() + " を解析できた");
                continue;
            }
            files++;
            unresolved += p.stats.names_unresolved;
            // 木から辿れる式はすべて型が付くはず (testdata は意図的な穴を
            // 含まない)。**アリーナを舐めない** — パーサが先読みして捨てた
            // ノードが残っていて、そちらは型付けの対象ではない。
            // 名前つき引数の左辺 (input.align = 32 の input.align) は指示子で、
            // 型を付ける対象ではない (bench/coverage.cpp と同じ線引き)。
            for (auto& mod : p.modules) {
                std::set<std::uint32_t> designator;
                visit_all(p.arena, mod, [&](NodeAny n) {
                    if (auto na = n.as_any<NamedArgument>(); na && na.ref(p.arena)->name) {
                        visit_all(p.arena, na.ref(p.arena)->name, [&](NodeAny m) {
                            designator.insert(m.id());
                            return true;
                        });
                    }
                    return true;
                });
                visit_all(p.arena, mod, [&](NodeAny n) {
                    if (auto e = n.as_any<Expr>(); e && !designator.contains(e.id()) && !e.ref(p.arena)->type) {
                        untyped++;
                    }
                    return true;
                });
            }
        }
        check(files > 0, std::format("testdata を {} 本読んだ", files));
        check(unresolved == 0, std::format("未解決の名前が無い (実際 {})", unresolved));
        check(untyped == 0, std::format("型の付かない式が無い (実際 {})", untyped));
    }

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        print_line(stderr, "usage: nast_pipeline_test <testdata ディレクトリ>");
        return 2;
    }
    std::filesystem::path dir = argv[1];
    test_receiver(dir);
    test_self_keyword(dir);
    test_available(dir);
    test_enum_defined(dir);
    test_field_io(dir);
    test_field_expected(dir);
    test_bit_group(dir);
    test_routed_bit_group(dir);
    test_bit_layout(dir);
    test_align(dir);
    test_literal_local(dir);
    test_implicit_int(dir);
    test_query(dir);
    test_corpus(dir);
    print_line("");
    print_line("{}", failures ? std::format("{} 件 NG", failures) : "全部 ok");
    return failures ? 1 : 0;
}
