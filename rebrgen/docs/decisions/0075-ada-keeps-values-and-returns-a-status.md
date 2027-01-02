# ebm2ada は値を値のまま持ち、失敗を status で返す

## 日付

2026-12-29

## 判断

ebm2ada は Ada 2022 を出す。動く Ada が第 1 段階、SPARK の証明が第 2 段階だが、型と手続きの形は最初から SPARK で書ける物にする。

1. **値の持ち方**
   - 可変長の配列: 自前の runtime `Bgn` の generic package (`Vectors`、record 用の `Object_Vectors`、u8 用の `Byte_Vectors`)。仕様は SPARK で契約を持ち、中身 (private 部と body) は
     `SPARK_Mode (Off)` の controlled 型。代入すれば中身も複製され、解放は自動。
   - 固定長の配列: Ada の配列。
   - union: 既定値つきの判別子を持つ record。判別子が「どの arm が入っているか」を表す (C の [[0069-the-tag-of-a-union-in-c]] と同じ考え)。
   - Option は作らない。`if` の中の field は、`Has_X (Self)` と、`Pre => Has_X (Self)` の `Get_X (Self)` の 2 つの関数にする。
   - 自分を含む形式: その形式ごとの、中身を複製する箱の型 (これも中だけ `SPARK_Mode (Off)`)。配列でない 1 つの値の field は `X_Vectors.Box`
     という名前にして、配列の `Vector` と型の名前で区別できるようにする。
   - enum: `type Kind is new Unsigned_8` と定数。member に無い値も持てる。
2. **失敗の伝え方**: decode と encode は `St : out Status` を返す手続き。例外は使わない。
   `Status` は `Ok`、種類 (`Kind`、[[0074-an-error-says-where-and-why]] の種類。成功は `None`)、道 (`Path`)、文 (`Message`)、
   不足の時の `Needed` / `Left` / `Offset` を持つ普通の record。`Bgn.Image (St)` が 1 行の文にする。
3. **整数**: 幅以上で最小の `Interfaces.Unsigned_8 .. 64` と `Integer_8 .. 64`。範囲は encode で検査する。符号付きの `+` `-` `*` は
   折り返す関数を通す (Ada の演算は溢れると例外になる)。bit field は shift と mask で、record representation clause は使わない。
4. **入力と出力**: 入力は `Data : Bytes` と、位置と終わりを持つ `Cursor`。subrange は同じ `Data` に別の `Cursor` を作るだけで、複製しない。
   出力は伸びる byte 列。stream は後。
5. **名前**: 1 つの .bgn が 1 つの package。名前は option で決める。runtime は別の package で、どの .bgn から作っても同じ内容。

## 動機

- write once generate any language code。証明のできる言語を足す。
- 後から SPARK に合わせて型を変えると、使う側の code が全部変わる。

GNATprove 16.2 (`--level=1`) で、小さい試作を実際に通して決めた。

| 試した形 | 結果 |
| --- | --- |
| `Ada.Containers.Vectors` を持つ record | SPARK の外。その型を持つ全部の format が証明できない |
| access 型 (所有権) の可変長の配列、自分を含む型、複製、解放 | 証明できる。ただし field を値で返す関数が書けず、普通の Ada では代入が中身を共有する |
| SPARKlib の formal vector | 試せていない。使う側が SPARKlib を library として作る必要があり、そのままでは project が開けなかった |
| 自前の `Vectors` + 判別子つき union + status を返す decode | 32 件の検査が全部証明できた。gnatmake でも動いた |
| 例外 + `Exceptional_Cases` の手続き | 証明できる。所有権のある引数には `aliased` が要る |
| 判別子 `Ok` を持ち、失敗の時だけ種類と文を持つ `Status` | 3 件が未証明。`St` を返す全部の手続きに `Pre => not St'Constrained` が要る |
| 判別子の無い `Status` に種類を足す (採った形) | 全部証明できた |
| 例外を出す関数に `Exceptional_Cases` | 書けない (関数には付けられない) |

例外にしない理由: 証明は手続きに限ればできるので「例外では証明できない」からではない。
式の中で呼ぶ関数は例外を伝えられず、結局そこは前もって検査する事になる。失敗の道が 2 種類になるより、1 種類にする。

### 失う物

- 可変長の配列の中身は証明されず、runtime の試験だけが頼りになる。量は小さく保つ。
- 判別子つきの union の長所 (memory、入っている arm が型に出る) と引き換えに、arm を替える時は union ごと代入する。
- status は呼ぶ側が見落とせる。GNATprove の flow 解析は見落としを warning にするが、普通の Ada の compiler はしない。
- modular 型を幅ごと (`mod 2 ** 3`) に作れば範囲の検査が要らないが、使う側の変換が増えるので採らなかった。
- representation clause なら bit field を書かずに済むが、byte 順と bit 順が処理系に依存し、.bgn の順を全部は表せない。

### 何を証明した事になり、何を信じているか

- **証明した事になる物** (第 2 段階で契約を出した後): 生成した手続きの本体が、呼ぶ runtime の契約の前提を必ず満たす事と、範囲外の添字、
  0 割り、溢れ、初期化前の読み出しが無い事。`Bgn` の読み書きと数の関数の本体も GNATprove の対象に入れてある。
- **信じている物**:
  - `Vectors` / `Object_Vectors` / `Byte_Vectors` の中身。GNATprove は契約だけを見て、本体 (access 型、`Adjust`、`Finalize`) は見ない。
    契約と本体が食い違えば、証明は誤った前提の上に立つ。実際に 2 つ食い違っていた (空の `To_Bytes` の最初の添字と、NaN を入れた後の「入れた値と同じ」)。どちらも `-gnata` の実行で見つかった。
    だから `test/ada_runtime/run.py` が本体を動かす: 空、複製、最大の長さ、範囲外、全ての確保を 1 回ずつ失敗、二重解放、解放の漏れ。
  - `Ref` (要素そのものへの access)。`SPARK_Mode => Off` で、これを使う本体は証明の対象にできない。
  - 整数と float の間の bit の変換 (`Unchecked_Conversion`)。どの bit も正しい値になる事を F32 / F64 では証明できず、2 件が残る。
- **確保に失敗した時**: 例外 (`Storage_Error`、複製の途中なら `Program_Error`) になり、元の値は壊れず、作りかけの memory も戻る。
  Ada は `Adjust` が例外を出した object を `Finalize` しないので、`Vectors` の `Adjust` が自分で片付け、要素は空で作ってから代入する
  (allocator の初期値にすると、途中で失敗した時に誰も解放しない)。試験は 47 か所の失敗で漏れ 0 を確かめる。

### 生成する契約 (第 2 段階)

- package は `with SPARK_Mode`。decode には `Pre => Bgn.Valid (Data, Input)` と
  `Post => Bgn.Valid (Data, Input) and then Bgn.Goes_On (Input'Old, Input)` を付ける: 位置は入力の中にあり、前に戻らず、終わりは動かない。
  loop には同じ事を `Loop_Invariant` で書く (subrange の `Cursor` も)。
- `Has_X` の本体は、書けるなら式の関数にする。証明は手続きの本体を見ないので、`Get_X` の前提が `Has_X` から分からなくなる。
- `.bgn` の `fn` には、必ず読む `Get_X` の分の `Has_X` を、そこへ行く条件と一緒に `Pre` として付ける
  (`Pre => (if Self.Mask = 1 then Has_MaskingKey (Self))`)。値を返すだけの関数は失敗を伝えられず、無い field を読めば例外になるので、
  何が要るかを呼ぶ側に見せる。呼ぶ関数の前提は引き継ぐ。関数の始めの値で言えない物 (中の変数に依る条件、`Self` を変えた後) は付けない:
  付け過ぎると、正しい呼び出しを断る。encode / decode には付けない (`St` で失敗を返す)。試験は `test/ada_preconditions/run.py`。
- `Has_X` と `Set_X` にも前提は付けない。条件の中で読む field が無ければ、`Has_X` は `False`、`Set_X` の `Done` は `False` にする
  (`is (Has_Value (Self.Hdr.Type_2) and then ...)`)。何も入れていない値に聞けるようにするため。
- state を受け取る encode / decode は、必ず読む state の値が無ければ、始めに `St` の失敗にする (encode は `Bad_Value`、decode は `Invalid`)。
  `Pre` にすると、state を渡さない呼び出し (中で空の state を作る) が例外のまま残る。見るのは state が変わりうる所の手前まで。
- encode / decode の `Post` に、成功した後にある物を書く (`(if St.Ok then Has_Value (Self))`)。`fn` の `Pre` が増えた分、
  呼ぶ側の証明に要る。書くのは、形式の `fn` の前提に出る `Has_X`、他の形式の code が直接読む getter の `Has_X`、どこかで中を読む field の型の分だけ
  (全部の field に書くと、field が 20 個の形式で証明が時間切れになった)。`-gnata` なら動かす時にも確かめられるので、
  本体と getter の分岐の条件が同じで、その後で書き換えず、途中で return しないと見て分かる時だけにする。
- 配列に足す時は `Append (V, X, St)` を使う。数が上限に着いたら `St` で失敗するので、前提が要らない。
- 内容の正しさ (encode した物を decode すると戻る) は契約に無い。証明するのは、実行時の誤りが無い事と、上の位置の事だけ。
- package 全体が `SPARK_Mode => Off` になるのは、次の 2 つ。生成 code の `--  Not in SPARK: <理由>` に理由を書く。
  - 自分を含む型がある (箱の型が access を使う)。
  - `Self` か状態変数を変えながら値を返す関数がある (SPARK の関数は引数を変えられない)。
- `Ref` を使う本体は、その本体だけ `SPARK_Mode => Off` にする。

`test/ada_proof/run.py` が全部の source を測る。source ごとに PROVED / UNPROVED / OFF / REFUSED / ERROR / TIME のどれかで、
未証明は種類ごとに数える。`--level` は 1、1 つの source に 300 秒が既定。

### 範囲の中の不足

[[0074-an-error-says-where-and-why]] の「範囲の中の不足は誤り」は、`Cursor` の `Fixed` で決める。長さの決まった範囲の `Cursor` は `Fixed` が真で、
不足した時の種類は、真なら `Invalid`、偽なら `Short_Input`。同じ decode が範囲の中からも外からも呼ばれるので、生成する時には決められず、値で運ぶ。

- `subrange(n)` と `subrange(n, off)`: 真。範囲の byte そのものが足りない時は、範囲を取る元の `Cursor` に従う。
- `subrange(.., off)`: 入力全体の `Cursor` に従う。
- `input = data`: data が長さつきなら真、`[..]` なら data を読んだ `Cursor` に従う。

試験は `test/ada_errors/run.py` (種類と文)。範囲の中の範囲と、範囲の中の offset も見る。

### 複製の費用

decode は要素を変数に読んでから `Append` で複製する。要素は 1 つずつ別の memory にあるので、伸ばす時に前の要素は複製しない
(500 個で 1008 回、5000 個で 10012 回の確保)。ただし入れ子の 1 段ごとに中身が 1 回複製される。
`Sheet` > `Row` > `Cell` > bytes の 2 段の入れ子で、cell 1 つにつき約 6 回の確保 (内容の 3 重の複製)。件数に比例し、深さにも比例する。
変数から移す手続きにすれば減らせるが、まだ作っていない。

## 具体例

```ada
type Packet is record
   Len  : Bgn.U16 := 0;
   Data : Bgn.Byte_Vector;
end record;

procedure Decode (Self : in out Packet; Data : Bgn.Bytes; Input : in out Bgn.Cursor; St : out Bgn.Status);

Bgn.Read (Data, Input, 2, False, Self.Len, St);
if not St.Ok then
   return;
end if;
```

## これは X を意味しない

- **出力が全部証明済み、という意味ではない。** 契約と loop の不変条件は出すが、証明が付くかは形式による。数は `test/ada_proof/run.py` で測る。
- **例外が起きない、という意味ではない。** 無い要素、0 割り、無い field になりうる `fn` は status を返す procedure になるが
  (ADR 0057)、手で組み立てて条件の field と中身が食い違う object や、`ebmgen --no-function-check` で切った時は、
  Ada の検査で例外になる (未定義の動作にはならない)。
- **memory が足りない時に status が返る、という意味ではない。** 例外になる。
- **NaN を扱う形式が証明できる、という意味ではない。** SPARK は float の NaN と無限大を認めない。

## 代替案

- **access 型の所有権で書く**: 却下。証明の範囲は広いが、普通の Ada で使う人が代入しただけで中身が共有される。
- **`Ada.Containers` で先に動かし、後で替える**: 却下。公開する型が後で変わる。
- **union の member を record に並べる**: 却下。判別子が要らず簡単だが、入っていない member も読めてしまう。
