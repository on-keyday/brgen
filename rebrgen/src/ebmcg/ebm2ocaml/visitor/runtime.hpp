/*license*/
#pragma once
#include <string_view>

namespace CODEGEN_NAMESPACE {

    // What every generated file has before its formats (ADR 0077). It is a module of the file:
    // two files in one program do not share it. The modules of the standard library are named
    // from Stdlib, as a format of the file can have the name of one.
    constexpr std::string_view ocaml_runtime = R"OCAML(module Bgn = struct
  (* The kinds of a failure (ADR 0074). A program tells failures apart by the kind; the text can change.
     `Short_input: the input ends too early; `Invalid: the input is wrong, or ends inside a range of
     a known length; `Value: a value cannot be written; `Short_output: there is no room to write to
     (not here: the output grows); `Unsupported: the generated code cannot do it *)
  type kind = [ `Short_input | `Invalid | `Value | `Short_output | `Unsupported ]

  (* path: the field as "Message.body", or the format or the function ("" if none). message starts
     with it. offset: where the read or the write that failed starts (-1 if it is not known).
     needed: of a `Short_input, decode needs at least this many bytes more (0 if it is not known) *)
  type error = { kind : kind; path : string; message : string; offset : int; needed : int }

  exception Failed of error

  let kind_name : kind -> string = function
    | `Short_input -> "short-input"
    | `Invalid -> "invalid"
    | `Value -> "value"
    | `Short_output -> "short-output"
    | `Unsupported -> "unsupported"

  let to_string (e : error) : string =
    if e.offset >= 0 then Stdlib.Printf.sprintf "%s (%s, at offset %d)" e.message (kind_name e.kind) e.offset
    else Stdlib.Printf.sprintf "%s (%s)" e.message (kind_name e.kind)

  let fail ?(offset = -1) ?(needed = 0) (kind : kind) (path : string) (what : string) : 'a =
    let message = if path = "" then what else path ^ ": " ^ what in
    raise_notrace (Failed { kind; path; message; offset; needed })

  (* fail as a statement *)
  let throw ?(offset = -1) ?(needed = 0) (kind : kind) (path : string) (what : string) : unit =
    fail ~offset ~needed kind path what

  (* The input: the bytes from pos up to limit are the ones that are left *)
  type input = { buf : string; mutable pos : int; limit : int }

  let count_bytes (n : int) : string = if n = 1 then "1 byte" else Stdlib.Printf.sprintf "%d bytes" n

  let input_ends (i : input) (n : int) (path : string) : 'a =
    let left = i.limit - i.pos in
    fail ~offset:i.pos ~needed:(n - left) `Short_input path
      (Stdlib.Printf.sprintf "input ends: %s needed, %d left" (count_bytes n) left)

  let need (i : input) (n : int) (path : string) : unit =
    if n < 0 then fail ~offset:i.pos `Invalid path (Stdlib.Printf.sprintf "a length is negative: %d" n)
    else if n > i.limit - i.pos then input_ends i n path

  let remaining (i : input) : int = i.limit - i.pos

  (* the next n bytes of the input, as an input of their own; the input goes past them *)
  let sub_input (i : input) (n : int) (path : string) : input =
    if n < 0 then fail ~offset:i.pos `Invalid path (Stdlib.Printf.sprintf "a length is negative: %d" n);
    let left = i.limit - i.pos in
    if n > left then
      fail ~offset:i.pos ~needed:(n - left) `Short_input path
        (Stdlib.Printf.sprintf "input ends: the range needs %s, %d left" (count_bytes n) left);
    let sub = { buf = i.buf; pos = i.pos; limit = i.pos + n } in
    i.pos <- i.pos + n;
    sub

  let no_input : input = { buf = ""; pos = 0; limit = 0 }

  (* the whole input, from where the public decode started (ADR 0061) *)
  let whole_of (i : input) : input = { buf = i.buf; pos = i.pos; limit = i.limit }

  (* the bytes of the whole input from off, n of them or up to its end *)
  let input_at (whole : input) (off : int) (n : int option) (path : string) : input =
    if off < 0 then fail `Invalid path (Stdlib.Printf.sprintf "an offset is negative: %d" off);
    let left = whole.limit - whole.pos in
    (match n with
     | Some n when n >= 0 && n > left - off ->
       fail ~offset:(whole.pos + off) ~needed:(n - (left - off)) `Short_input path
         (Stdlib.Printf.sprintf "subrange out of the input: %d bytes at offset %d, but the input has %d" n off left)
     | _ -> ());
    if off > left then
      fail ~offset:whole.limit ~needed:(off - left) `Short_input path
        (Stdlib.Printf.sprintf "the offset %d is after the end of the input (%s)" off (count_bytes left));
    match n with
    | None -> { buf = whole.buf; pos = whole.pos + off; limit = whole.limit }
    | Some n ->
      let at = { buf = whole.buf; pos = whole.pos + off; limit = whole.limit } in
      need at n path;
      { buf = whole.buf; pos = at.pos; limit = at.pos + n }

  let input_of_bytes (b : bytes) : input =
    { buf = Stdlib.Bytes.to_string b; pos = 0; limit = Stdlib.Bytes.length b }

  let read_bytes (i : input) (n : int) (path : string) : bytes =
    need i n path;
    let b = Stdlib.Bytes.create n in
    Stdlib.Bytes.blit_string i.buf i.pos b 0 n;
    i.pos <- i.pos + n;
    b

  let peek_bytes (i : input) (n : int) (path : string) : bytes =
    need i n path;
    let b = Stdlib.Bytes.create n in
    Stdlib.Bytes.blit_string i.buf i.pos b 0 n;
    b

  (* an unsigned integer of n bytes, n <= 7 *)
  let read_uint (i : input) (n : int) (big : bool) (path : string) : int =
    need i n path;
    let p = i.pos in
    let v = ref 0 in
    if big then for k = 0 to n - 1 do v := (!v lsl 8) lor Stdlib.String.get_uint8 i.buf (p + k) done
    else for k = n - 1 downto 0 do v := (!v lsl 8) lor Stdlib.String.get_uint8 i.buf (p + k) done;
    i.pos <- p + n;
    !v

  let read_u8 (i : input) (path : string) : int =
    need i 1 path;
    let v = Stdlib.String.get_uint8 i.buf i.pos in
    i.pos <- i.pos + 1;
    v

  let read_u16 (i : input) (big : bool) (path : string) : int =
    need i 2 path;
    let v = if big then Stdlib.String.get_uint16_be i.buf i.pos else Stdlib.String.get_uint16_le i.buf i.pos in
    i.pos <- i.pos + 2;
    v

  let read_u32 (i : input) (big : bool) (path : string) : int =
    need i 4 path;
    let v = if big then Stdlib.String.get_int32_be i.buf i.pos else Stdlib.String.get_int32_le i.buf i.pos in
    i.pos <- i.pos + 4;
    Stdlib.Int32.to_int v land 0xFFFF_FFFF

  let read_u64 (i : input) (big : bool) (path : string) : int64 =
    need i 8 path;
    let v = if big then Stdlib.String.get_int64_be i.buf i.pos else Stdlib.String.get_int64_le i.buf i.pos in
    i.pos <- i.pos + 8;
    v

  (* the value of the low n bits as a signed integer *)
  let sign_extend (v : int) (n : int) : int = (v lsl (Stdlib.Sys.int_size - n)) asr (Stdlib.Sys.int_size - n)

  let read_int (i : input) (n : int) (big : bool) (path : string) : int = sign_extend (read_uint i n big path) (8 * n)

  (* The output grows: there is no `Short_output *)
  type output = Stdlib.Buffer.t

  let write_uint (o : output) (n : int) (big : bool) (v : int) : unit =
    if big then for k = n - 1 downto 0 do Stdlib.Buffer.add_uint8 o ((v lsr (8 * k)) land 0xff) done
    else for k = 0 to n - 1 do Stdlib.Buffer.add_uint8 o ((v lsr (8 * k)) land 0xff) done

  let write_u64 (o : output) (big : bool) (v : int64) : unit =
    if big then Stdlib.Buffer.add_int64_be o v else Stdlib.Buffer.add_int64_le o v

  (* the first n bytes of b *)
  let write_bytes (o : output) (b : bytes) (n : int) (path : string) : unit =
    if n < 0 || n > Stdlib.Bytes.length b then
      fail ~offset:(Stdlib.Buffer.length o) `Value path
        (Stdlib.Printf.sprintf "%d bytes are written, but there are %d" n (Stdlib.Bytes.length b));
    Stdlib.Buffer.add_subbytes o b 0 n

  let index_error (i : int) (n : int) : 'a =
    fail `Invalid "" (Stdlib.Printf.sprintf "index %d is out of range: the length is %d" i n)

  let byte_at (b : bytes) (i : int) : int =
    if i < 0 || i >= Stdlib.Bytes.length b then index_error i (Stdlib.Bytes.length b);
    Stdlib.Bytes.unsafe_get b i |> Stdlib.Char.code

  let set_byte (b : bytes) (i : int) (v : int) : unit =
    if i < 0 || i >= Stdlib.Bytes.length b then index_error i (Stdlib.Bytes.length b);
    Stdlib.Bytes.unsafe_set b i (Stdlib.Char.unsafe_chr (v land 0xff))

  let at (a : 'a array) (i : int) : 'a =
    if i < 0 || i >= Stdlib.Array.length a then index_error i (Stdlib.Array.length a);
    Stdlib.Array.unsafe_get a i

  let set (a : 'a array) (i : int) (v : 'a) : unit =
    if i < 0 || i >= Stdlib.Array.length a then index_error i (Stdlib.Array.length a);
    Stdlib.Array.unsafe_set a i v

  (* an array of n elements that has room for the bytes that are left: the length comes from the input *)
  let make_array (n : int) (make : unit -> 'a) : 'a array =
    if n < 0 then fail `Invalid "" (Stdlib.Printf.sprintf "a length is negative: %d" n);
    Stdlib.Array.init n (fun _ -> make ())

  let div (a : int) (b : int) : int = if b = 0 then fail `Invalid "" "division by zero" else a / b
  let rem (a : int) (b : int) : int = if b = 0 then fail `Invalid "" "division by zero" else a mod b
  let udiv64 (a : int64) (b : int64) : int64 = if b = 0L then fail `Invalid "" "division by zero" else Stdlib.Int64.unsigned_div a b
  let urem64 (a : int64) (b : int64) : int64 = if b = 0L then fail `Invalid "" "division by zero" else Stdlib.Int64.unsigned_rem a b
  let div64 (a : int64) (b : int64) : int64 = if b = 0L then fail `Invalid "" "division by zero" else Stdlib.Int64.div a b
  let rem64 (a : int64) (b : int64) : int64 = if b = 0L then fail `Invalid "" "division by zero" else Stdlib.Int64.rem a b

  (* shifts of an amount of the width or more give 0 (or the sign) *)
  let shl (v : int) (n : int) : int = if n < 0 || n >= Stdlib.Sys.int_size then 0 else v lsl n
  let shr (v : int) (n : int) : int = if n < 0 || n >= Stdlib.Sys.int_size then (if v < 0 then -1 else 0) else v asr n
  let shl64 (v : int64) (n : int) : int64 = if n < 0 || n >= 64 then 0L else Stdlib.Int64.shift_left v n
  let shr64 (v : int64) (n : int) : int64 = if n < 0 || n >= 64 then 0L else Stdlib.Int64.shift_right_logical v n
  let sar64 (v : int64) (n : int) : int64 = if n < 0 || n >= 64 then (if v < 0L then (-1L) else 0L) else Stdlib.Int64.shift_right v n

  (* the public decode: a failure is a value *)
  let decode (f : input -> 'a) (pos : int) (data : string) : ('a * int, error) result =
    if pos < 0 || pos > Stdlib.String.length data then
      Stdlib.Error { kind = `Invalid; path = ""; offset = pos; needed = 0;
                     message = Stdlib.Printf.sprintf "the position %d is not in the input" pos }
    else
      let i = { buf = data; pos; limit = Stdlib.String.length data } in
      match f i with
      | v -> Stdlib.Ok (v, i.pos)
      | exception Failed e -> Stdlib.Error e

  (* the public encode: an encode has no input that could go on, so a failure is of a value *)
  let encode (f : output -> unit) (o : output) : (unit, error) result =
    match f o with
    | () -> Stdlib.Ok ()
    | exception Failed e ->
      let kind = match e.kind with `Invalid | `Short_input -> `Value | k -> k in
      Stdlib.Error { e with kind; needed = 0 }

  (* The bytes of a range of a known length are there: an end inside it is wrong data *)
  (* an array that a loop appends to grows twice at a time, and is cut to its length after the loop *)
  type 'a grow = { mutable items : 'a array; mutable n : int }
  let grow_of (a : 'a array) : 'a grow = { items = a; n = Stdlib.Array.length a }
  let grow_add (g : 'a grow) (v : 'a) : unit =
    if g.n = Stdlib.Array.length g.items then begin
      let items = Stdlib.Array.make (Stdlib.max 8 (2 * g.n)) v in
      Stdlib.Array.blit g.items 0 items 0 g.n;
      g.items <- items
    end;
    Stdlib.Array.unsafe_set g.items g.n v;
    g.n <- g.n + 1
  let grow_close (g : 'a grow) : 'a array =
    if g.n = Stdlib.Array.length g.items then g.items else Stdlib.Array.sub g.items 0 g.n
  let bytes_of_buffer (b : Stdlib.Buffer.t) : bytes = Stdlib.Buffer.to_bytes b
  let add_byte (b : Stdlib.Buffer.t) (v : int) : unit = Stdlib.Buffer.add_uint8 b (v land 0xff)
  let append_byte (a : bytes) (v : int) : bytes = Stdlib.Bytes.cat a (Stdlib.Bytes.make 1 (Stdlib.Char.unsafe_chr (v land 0xff)))
  let append (a : 'a array) (v : 'a) : 'a array = Stdlib.Array.append a [| v |]

  let u64_to_float (v : int64) : float =
    if Stdlib.Int64.compare v 0L >= 0 then Stdlib.Int64.to_float v
    else
      (* halved with the low bit kept, so that it rounds once *)
      let h = Stdlib.Int64.logor (Stdlib.Int64.shift_right_logical v 1) (Stdlib.Int64.logand v 1L) in
      Stdlib.Int64.to_float h *. 2.0

  (* an integer as a float that is narrowed after it: the bits below 53 are kept as one sticky bit,
     so that the value rounds once to f32 or f16 *)
  let narrow_of_i64 (unsigned : bool) (v : int64) : float =
    let neg = (not unsigned) && Stdlib.Int64.compare v 0L < 0 in
    let m = ref (if neg then Stdlib.Int64.neg v else v) in
    let k = ref 0 in
    while Stdlib.Int64.compare (Stdlib.Int64.shift_right_logical !m 53) 0L <> 0 do
      m := Stdlib.Int64.logor (Stdlib.Int64.shift_right_logical !m 1) (Stdlib.Int64.logand !m 1L);
      incr k
    done;
    let f = Stdlib.Float.ldexp (Stdlib.Int64.to_float !m) !k in
    if neg then -. f else f

  let unwrap (path : string) (v : 'a option) : 'a =
    match v with Some v -> v | None -> fail `Invalid path "the value is not there"

  let size_of_u64 (v : int64) : int =
    if Stdlib.Int64.compare v 0L < 0 || Stdlib.Int64.compare v (Stdlib.Int64.of_int Stdlib.max_int) > 0 then Stdlib.max_int
    else Stdlib.Int64.to_int v
  let size_of_i64 (v : int64) : int =
    if Stdlib.Int64.compare v (Stdlib.Int64.of_int Stdlib.max_int) > 0 then Stdlib.max_int
    else if Stdlib.Int64.compare v (Stdlib.Int64.of_int Stdlib.min_int) < 0 then Stdlib.min_int
    else Stdlib.Int64.to_int v

  (* the nearest f32 (ADR 0058); a finite value that becomes infinite fails *)
  let to_f32 (x : float) : float =
    let r = Stdlib.Int32.float_of_bits (Stdlib.Int32.bits_of_float x) in
    if Stdlib.Float.is_finite x && not (Stdlib.Float.is_finite r) then
      fail `Invalid "" (Stdlib.Printf.sprintf "%h is out of the range of f32" x)
    else r

  (* the bits of an f32 that is written: a finite value that becomes infinite fails (ADR 0058) *)
  let f32_bits (x : float) : int = Stdlib.Int32.to_int (Stdlib.Int32.bits_of_float (to_f32 x)) land 0xffffffff

  (* f16, which OCaml does not have: the value of the bits, and the bits of the nearest value
     (to the even one when it is in the middle) *)
  let f16_of_bits (h : int) : float =
    let e = (h lsr 10) land 0x1f and m = h land 0x3ff in
    let v =
      if e = 0 then Stdlib.Float.ldexp (Stdlib.float_of_int m) (-24)
      else if e = 31 then
        (* a NaN keeps its payload in the high bits of the mantissa of the float *)
        (if m = 0 then Stdlib.Float.infinity
         else Stdlib.Int64.float_of_bits (Stdlib.Int64.logor 0x7ff0000000000000L (Stdlib.Int64.shift_left (Stdlib.Int64.of_int m) 42)))
      else Stdlib.Float.ldexp (Stdlib.float_of_int (m + 1024)) (e - 25)
    in
    if h land 0x8000 <> 0 then -. v else v

  let round_even (f : float) : float =
    let fl = Stdlib.Float.of_int (Stdlib.int_of_float f) in
    let d = f -. fl in
    if d > 0.5 then fl +. 1.0 else if d < 0.5 then fl
    else if Stdlib.Float.rem fl 2.0 = 0.0 then fl else fl +. 1.0

  let bits_of_f16 (x : float) : int =
    let sign = if Stdlib.Float.sign_bit x then 0x8000 else 0 in
    let a = Stdlib.Float.abs x in
    if Stdlib.Float.is_nan x then begin
      let m = Stdlib.Int64.to_int (Stdlib.Int64.shift_right_logical (Stdlib.Int64.bits_of_float x) 42) land 0x3ff in
      sign lor 0x7c00 lor (if m = 0 then 0x200 else m)
    end
    else if a >= 65520.0 then sign lor 0x7c00
    else if a < Stdlib.Float.ldexp 1.0 (-14) then sign lor Stdlib.int_of_float (round_even (Stdlib.Float.ldexp a 24))
    else begin
      let _, ex = Stdlib.Float.frexp a in
      let e = ex - 1 in
      let m = Stdlib.int_of_float (round_even (Stdlib.Float.ldexp a (10 - e))) in
      let m, e = if m = 2048 then 1024, e + 1 else m, e in
      if e + 15 >= 31 then sign lor 0x7c00 else sign lor ((e + 15) lsl 10) lor (m - 1024)
    end

  (* the nearest f16; a finite value that becomes infinite fails *)
  let to_f16 (x : float) : float =
    let r = f16_of_bits (bits_of_f16 x) in
    if Stdlib.Float.is_finite x && not (Stdlib.Float.is_finite r) then
      fail `Invalid "" (Stdlib.Printf.sprintf "%h is out of the range of f16" x)
    else r

  let f16_bits (x : float) : int = bits_of_f16 (to_f16 x)

  let float_out (x : float) (what : string) : 'a =
    fail `Invalid "" (Stdlib.Printf.sprintf "%h is not a value of %s" x what)

  (* a float as an integer of n bits (n <= 63), toward 0 *)
  let float_to_int (unsigned : bool) (n : int) (x : float) : int =
    let t = Stdlib.Float.trunc x in
    let lo = if unsigned then 0.0 else -. (Stdlib.Float.ldexp 1.0 (n - 1)) in
    let hi = if unsigned then Stdlib.Float.ldexp 1.0 n else Stdlib.Float.ldexp 1.0 (n - 1) in
    if Stdlib.Float.is_nan t || t < lo || t >= hi then float_out x (Stdlib.Printf.sprintf "%c%d" (if unsigned then 'u' else 'i') n)
    else Stdlib.int_of_float t

  let float_to_i64 (x : float) : int64 =
    let t = Stdlib.Float.trunc x in
    if Stdlib.Float.is_nan t || t < -9223372036854775808.0 || t >= 9223372036854775808.0 then float_out x "i64"
    else Stdlib.Int64.of_float t

  let float_to_u64 (x : float) : int64 =
    let t = Stdlib.Float.trunc x in
    if Stdlib.Float.is_nan t || t < 0.0 || t >= 18446744073709551616.0 then float_out x "u64"
    else if t >= 9223372036854775808.0 then Stdlib.Int64.add (Stdlib.Int64.of_float (t -. 9223372036854775808.0)) Stdlib.Int64.min_int
    else Stdlib.Int64.of_float t

  (* a copy of a value that `a = b` would share: the bytes, the elements, or all that it holds *)
  let copy_bytes (b : bytes) : bytes = Stdlib.Bytes.copy b
  let copy_array (a : 'a array) : 'a array = Stdlib.Array.copy a
  let copy_deep (v : 'a) : 'a = Stdlib.Marshal.from_bytes (Stdlib.Marshal.to_bytes v []) 0

  let within (f : unit -> 'a) : 'a =
    match f () with
    | v -> v
    | exception Failed ({ kind = `Short_input; _ } as e) -> raise_notrace (Failed { e with kind = `Invalid; needed = 0 })
end
)OCAML";

}  // namespace CODEGEN_NAMESPACE
