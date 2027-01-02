/*license*/
#pragma once
#include <string>
#include <string_view>
#include "../codegen.hpp"

namespace CODEGEN_NAMESPACE {

    // What every generated file has before its formats, in the modules of the file: two files in one
    // program do not share it. @M@ is the module of the file.
    constexpr std::string_view elixir_runtime[] = {
        R"ELIXIR(defmodule @M@.Error do
  @moduledoc """
  What `decode` and `encode` give as `{:error, error}`, and what a getter, a setter or a function of
  the format raises. A program tells failures apart by `kind`; the text can change.

    * `:short_input` - the input ends too early
    * `:invalid` - the input is wrong, or ends too early inside a range of a known length
    * `:value` - a value cannot be written
    * `:short_output` - there is no room to write to (not in Elixir: the output grows)
    * `:unsupported` - the generated code cannot do it

  The other fields are nil if they are not known:

    * `path` - the field, as `"Message.body"`, or the format or the function; `message` starts with it
    * `offset` - where the read that failed starts, from the first byte of the input
    * `needed` - of a `:short_input`: with fewer bytes more than this decode cannot get past the field
  """
  @type kind :: :short_input | :invalid | :value | :short_output | :unsupported
  @type t :: %__MODULE__{
          kind: kind,
          path: String.t() | nil,
          message: String.t(),
          offset: non_neg_integer | nil,
          needed: pos_integer | nil
        }
  defexception [:path, :offset, :needed, kind: :invalid, message: ""]
end

defmodule @M@.Runtime do
  @moduledoc false
  alias @M@.Error

  @type special_float :: :infinity | :neg_infinity | {:nan, non_neg_integer}

  # `:end_of_input` is a `:short_input` that stays one in a range (see within); decode gives it its name
  @type kind :: Error.kind() | :end_of_input

  @spec fail(kind, String.t()) :: no_return
  def fail(kind, message), do: raise(Error, kind: kind, message: message)

  # more: the fields of the error that are known besides
  @spec fail(kind, String.t(), String.t(), keyword) :: no_return
  def fail(kind, path, message, more \\ [])
  def fail(kind, "", message, more), do: raise(Error, [kind: kind, message: message] ++ more)
  def fail(kind, path, message, more), do: raise(Error, [kind: kind, path: path, message: path <> ": " <> message] ++ more)

  # The public decode and encode: a failure is a value. The code that reads has only the bytes that are
  # left, so a failure says `{:left, n}` for its offset, and here it becomes one.
  def decode(data, f) do
    {value, rest} = f.()
    {:ok, value, rest}
  rescue
    e in Error ->
      kind = if e.kind == :end_of_input, do: :short_input, else: e.kind
      {:error, %{e | kind: kind, offset: offset(e.offset, {:at, byte_size(data)})}}
  end

  # An encode has no input that could go on
  def encode(f) do
    {:ok, f.()}
  rescue
    e in Error -> {:error, %{e | kind: encode_kind(e.kind), offset: nil, needed: nil}}
  end

  defp encode_kind(kind) when kind in [:invalid, :short_input, :end_of_input], do: :value
  defp encode_kind(kind), do: kind

  # The bytes of a range of a known length are there: an end inside it is wrong data. ends: the number
  # of bytes that come after the range, {:at, the offset of its end}, or nil if it is not a part of the input.
  # short: what an end inside it is if more input helps. `:short_input` for bytes that go on with the input
  # around them, `:end_of_input` for a range up to the end of the whole input: no range around it changes that.
  def within(ends, short \\ :invalid, f) do
    f.()
  rescue
    e in Error ->
      e = %{e | offset: offset(e.offset, ends)}
      kind = if e.kind == :short_input, do: short, else: e.kind
      reraise(%{e | kind: kind, needed: if(kind != :invalid, do: e.needed)}, __STACKTRACE__)
  end

  # The same for the bytes of a field (`input = data`): they are the whole input of what is read from them
  def within_bytes(ends, short \\ :invalid, f) do
    within(ends, short, fn ->
      try do
        f.()
      rescue
        e in Error -> reraise(%{e | kind: if(e.kind == :end_of_input, do: :short_input, else: e.kind)}, __STACKTRACE__)
      end
    end)
  end

  defp offset(_, nil), do: nil
  defp offset({:left, n}, {:at, ends}), do: ends - n
  defp offset({:left, n}, after_range), do: {:left, n + after_range}
  defp offset(known, _), do: known

  # The input is the binary of the bytes that are left, the output an iodata. The bytes that take
  # gives refer to the input, which stays in memory as long as they do: :binary.copy(v) makes them
  # independent, and --copy-bytes does it here for every field.
  @spec input_ends(binary, integer, String.t()) :: no_return
  def input_ends(r, n, path), do: short(r, n, path, "#{byte_count(n)} needed")

  defp short(r, n, path, what) do
    left = byte_size(r)
    fail(:short_input, path, "input ends: #{what}, #{left} left", offset: {:left, left}, needed: n - left)
  end

  defp byte_count(1), do: "1 byte"
  defp byte_count(n), do: "#{n} bytes"

  # One pattern reads all of these, each with its path and its number of bytes: the first one that is not there
  @spec input_ends(binary, [{String.t(), integer}]) :: no_return
  def input_ends(r, [{_, n} | reads]) when byte_size(r) >= n and reads != [], do: input_ends(binary_part(r, n, byte_size(r) - n), reads)
  def input_ends(r, [{path, n} | _]), do: input_ends(r, n, path)

  def take(r, n, path) when n < 0, do: fail(:invalid, path, "a length is negative: #{n}", offset: {:left, byte_size(r)})

  def take(r, n, path) do
    case r do
      <<v::binary-size(^n), r::binary>> -> {@COPY@, r}
      _ -> input_ends(r, n, path)
    end
  end

  def peek(r, n, path), do: elem(take(r, n, path), 0)

  # The bytes of a subrange
  def take_range(r, n, path) when n < 0, do: fail(:invalid, path, "subrange length out of range: #{n}", offset: {:left, byte_size(r)})

  def take_range(r, n, path) do
    case r do
      <<v::binary-size(^n), r::binary>> -> {v, r}
      _ -> short(r, n, path, "the range needs #{byte_count(n)}")
    end
  end

  # The range of n bytes at the offset of the whole input; no length: up to its end
  def range_at(whole, path, offset, n \\ nil) do
    size = byte_size(whole)
    n = if n == nil, do: max(size - offset, 0), else: n

    if offset < 0 or n < 0 or offset + n > size do
      text = "subrange out of the input: #{n} bytes at offset #{offset}, but the input has #{size}"

      if offset < 0 or n < 0,
        do: fail(:invalid, path, text),
        else: fail(:end_of_input, path, text, offset: offset, needed: offset + n - size)
    end

    binary_part(whole, offset, n)
  end

  # The bytes of a subrange that encode made
  def exact(io, n, path) do
    b = IO.iodata_to_binary(io)

    if byte_size(b) != n do
      fail(:value, path, "subrange length mismatch: expected #{n}, got #{byte_size(b)}")
    end

    b
  end

  # The bytes of a field of n bytes
  def bytes(v, n, _) when is_binary(v) and byte_size(v) == n, do: v
  def bytes(v, n, path) when is_binary(v), do: fail(:value, path, "#{byte_count(n)} needed, but the value has #{byte_size(v)}")
  def bytes(_, n, path), do: fail(:value, path, "a binary of #{byte_count(n)} needed")

  # The first n bytes of a buffer
  def first(v, n) when n <= byte_size(v), do: binary_part(v, 0, n)

  def loop(state, f) do
    case f.(state) do
      {:cont, state} -> loop(state, f)
      {:halt, state} -> state
    end
  end

  # An array of bytes is a binary, another one a list; a list that a loop indexes is a tuple there
  def len(a) when is_binary(a), do: byte_size(a)
  def len(a) when is_list(a), do: length(a)
  def len(a) when is_tuple(a), do: tuple_size(a)
  def len(a), do: not_array(a)

  def at(a, i) when is_binary(a) and i >= 0 and i < byte_size(a), do: :binary.at(a, i)
  def at(a, i) when is_tuple(a) and i >= 0 and i < tuple_size(a), do: elem(a, i)
  def at(a, i) when is_list(a) and i >= 0, do: nth(a, i, i, a)
  def at(a, i), do: out_of_range(a, i)

  defp nth([v | _], 0, _, _), do: v
  defp nth([_ | l], n, i, a), do: nth(l, n - 1, i, a)
  defp nth([], _, i, a), do: out_of_range(a, i)

  def put(a, i, v) when is_binary(a) and i >= 0 and i < byte_size(a) do
    <<head::binary-size(^i), _, tail::binary>> = a
    <<head::binary, v, tail::binary>>
  end

  def put(a, i, v) when is_list(a) and i >= 0 do
    case Enum.split(a, i) do
      {head, [_ | tail]} -> head ++ [v | tail]
      _ -> out_of_range(a, i)
    end
  end

  def put(a, i, _), do: out_of_range(a, i)

  def append(a, v) when is_binary(a), do: <<a::binary, v>>
  def append(a, v) when is_list(a), do: a ++ [v]
  def append(a, _), do: not_array(a)

  # The elements that a loop added, the last one first, after those that were there
  def gathered([], items), do: Enum.reverse(items)
  def gathered(a, items), do: a ++ Enum.reverse(items)

  def index_table(a) when is_list(a), do: List.to_tuple(a)
  def index_table(a), do: a

  # The elements of an array to write: exactly n of them
  def elements(a, n) when is_list(a) and length(a) == n, do: a
  def elements(a, n) when is_list(a), do: fail(:value, "need #{n} elements but the length is #{length(a)}")
  def elements(a, _), do: not_array(a)

  @spec not_array(term) :: no_return
  defp not_array(_), do: fail(:value, "the value is not an array")

  @spec out_of_range(term, integer) :: no_return
  defp out_of_range(a, i), do: fail(:invalid, "index #{i} is out of range: the length is #{len(a)}")

  # A value that is not there
  def unwrap(nil), do: fail(:invalid, "the value is not set")
  def unwrap(v), do: v

  # A struct that is used: nil is what a struct written as %Format{} has in the place of another one
  def there(v, _) when is_map(v), do: v
  def there(_, path), do: fail(:value, path, "the value is not set")

  # Which of the structs is not there: the keys from a parameter of the function to each, and its path
  def missing(structs) do
    {_, _, path} = Enum.find(structs, {nil, [], ""}, fn {v, keys, _} -> not is_map(Enum.reduce(keys, v, &(is_map(&2) && Map.get(&2, &1)))) end)
    fail(:value, path, "the value is not set")
  end

  # An integer that is written has to fit in its field
  def check_uint(v, bits, _) when is_integer(v) and v >= 0 and v < Bitwise.bsl(1, bits), do: :ok
  def check_uint(v, bits, path), do: out_of_bits(v, bits, path)
  def check_int(v, bits, _) when is_integer(v) and v >= -Bitwise.bsl(1, bits - 1) and v < Bitwise.bsl(1, bits - 1), do: :ok
  def check_int(v, bits, path), do: out_of_bits(v, bits, path)

  @spec out_of_bits(term, pos_integer, String.t()) :: no_return
  defp out_of_bits(v, 1, path) when is_integer(v), do: fail(:value, path, "does not fit in 1 bit")
  defp out_of_bits(v, bits, path) when is_integer(v), do: fail(:value, path, "does not fit in #{bits} bits")
  defp out_of_bits(_, _, path), do: fail(:value, path, "not an integer")

  # A member of a union is a map with the name of its arm; the first use of an arm makes it
  def init_arm(%{arm: arm} = v, %{arm: arm}), do: v
  def init_arm(_, default), do: default
  def check_arm(%{arm: arm}, arm, _), do: :ok
  def check_arm(_, _, path), do: check(false, path)
  def check(true, _), do: :ok
  def check(false, path), do: fail(:value, path, "the union holds another case than its condition chooses")
  def arm?(%{arm: arm}, arm), do: true
  def arm?(_, _), do: false

  # The value of a member of a union
  def arm(%{arm: arm} = v, arm), do: v
  def arm(_, _), do: fail(:invalid, "the union field does not hold the member that is read")

)ELIXIR",
        R"ELIXIR(  # An integer has no width: its low bits as one of `bits` bits
  def signed(v, bits) do
    <<v::signed-size(^bits)>> = <<v::size(bits)>>
    v
  end

  # << and >> of a negative number of bits or of 64 or more
  def shl(_, n) when n < 0 or n >= 64, do: 0
  def shl(a, n), do: Bitwise.bsl(a, n)
  def shr(a, n) when n < 0 or n >= 64, do: if(a < 0, do: -1, else: 0)
  def shr(a, n), do: Bitwise.bsr(a, n)

  # / and % round to zero, as in C
  def div(_, 0), do: fail(:invalid, "division by zero")
  def div(a, b), do: Kernel.div(a, b)
  def rem(_, 0), do: fail(:invalid, "division by zero")
  def rem(a, b), do: Kernel.rem(a, b)

  def int(v) when is_boolean(v), do: if(v, do: 1, else: 0)
  def int(v), do: v

  # A float of the BEAM is finite: :infinity, :neg_infinity and {:nan, bits of the f64} are the others
  def f64(bits) do
    case <<bits::64>> do
      <<v::float-64>> -> v
      <<0::1, _::11, 0::52>> -> :infinity
      <<1::1, _::11, 0::52>> -> :neg_infinity
      _ -> {:nan, bits}
    end
  end

  def f64bits(:infinity), do: 0x7FF0000000000000
  def f64bits(:neg_infinity), do: 0xFFF0000000000000
  def f64bits({:nan, bits}), do: bits

  def f64bits(v) when is_number(v) do
    <<bits::64>> = <<v::float-64>>
    bits
  end

  def f64bits(_), do: not_float()

  def f32(bits) do
    case <<bits::32>> do
      <<v::float-32>> -> v
      <<sign::1, _::8, fraction::23>> -> special(sign, Bitwise.bsl(fraction, 29))
    end
  end

  def f32bits(v), do: narrow(v, 8, 23)

  def f16(bits) do
    case <<bits::16>> do
      <<sign::1, 31::5, fraction::10>> -> special(sign, Bitwise.bsl(fraction, 42))
      <<v::float-16>> -> v
    end
  end

  def f16bits(v), do: narrow(v, 5, 10)

  defp special(sign, fraction) do
    <<bits::64>> = <<sign::1, 0x7FF::11, fraction::52>>
    f64(bits)
  end

  # Rounds to the nearest, and to even in the middle
  defp narrow(v, exponent_bits, fraction_bits) do
    <<sign::1, exponent::11, fraction::52>> = <<f64bits(v)::64>>
    max = Bitwise.bsl(1, exponent_bits) - 1
    cut = 52 - fraction_bits
    # the exponent of the narrow float: below 1 the fraction loses more bits
    e = exponent - 1023 + Bitwise.bsr(max, 1)

    rest =
      cond do
        exponent == 0x7FF and fraction != 0 ->
          kept = Bitwise.bsr(fraction, cut)
          quiet = Bitwise.bsl(1, fraction_bits - 1)
          Bitwise.bsl(max, fraction_bits) + if(kept == 0, do: quiet, else: kept)

        exponent == 0x7FF or e >= max ->
          Bitwise.bsl(max, fraction_bits)

        e >= 1 ->
          round_even(Bitwise.bsl(e, 52) + fraction, cut)

        e < -fraction_bits ->
          0

        true ->
          round_even(Bitwise.bsl(1, 52) + fraction, cut + 1 - e)
      end

    Bitwise.bsl(sign, exponent_bits + fraction_bits) + rest
  end

  defp round_even(v, cut) do
    kept = Bitwise.bsr(v, cut)
    lost = v - Bitwise.bsl(kept, cut)
    half = Bitwise.bsl(1, cut - 1)
    if lost > half or (lost == half and Bitwise.band(kept, 1) == 1), do: kept + 1, else: kept
  end

  @spec not_float() :: no_return
  defp not_float(), do: fail(:value, "the value is not a float")

  def toF32(v), do: f32(f32bits(v))
  def toF16(v), do: f16(f16bits(v))
  # the f32 nearest to an integer: a float drops bits of it, so they are kept as one bit first
  def i2f32(v), do: toF32(sticky(v) / 1)
  def u2f32(v), do: i2f32(v)
  def u2f(v), do: v / 1
  defp sticky(v) when abs(v) <= 0x20000000000000, do: v
  defp sticky(v) when v < 0, do: -sticky(-v)
  defp sticky(v), do: if(Bitwise.band(v, 0x7FF) == 0, do: v, else: Bitwise.bor(Bitwise.bsl(Bitwise.bsr(v, 11), 11), 0x800))

  def f2i(v) when is_float(v), do: trunc(v)
  def f2i(_), do: fail(:invalid, "infinity and NaN have no integer")
  def f2u(v), do: f2i(v)

  def float?(v), do: is_float(v) or v in [:infinity, :neg_infinity] or match?({:nan, _}, v)

  # Arithmetic and order of floats, with infinity and NaN
  @nan {:nan, 0x7FF8000000000000}

  def fneg(v) do
    <<sign::1, rest::63>> = <<f64bits(v)::64>>
    <<bits::64>> = <<1 - sign::1, rest::63>>
    f64(bits)
  end

  def fadd({:nan, _} = a, _), do: a
  def fadd(_, {:nan, _} = b), do: b
  def fadd(a, b) when is_atom(a) and is_atom(b), do: if(a == b, do: a, else: @nan)
  def fadd(a, _) when is_atom(a), do: a
  def fadd(_, b) when is_atom(b), do: b
  def fadd(a, b), do: finite(fn -> a + b end, a)

  def fsub(a, b), do: fadd(a, fneg(b))

  def fmul({:nan, _} = a, _), do: a
  def fmul(_, {:nan, _} = b), do: b

  def fmul(a, b) when is_atom(a) or is_atom(b) do
    if a == 0 or b == 0, do: @nan, else: infinity(negative?(a) != negative?(b))
  end

  def fmul(a, b), do: finite(fn -> a * b end, if(negative?(a) == negative?(b), do: 1.0, else: -1.0))

  def fdiv({:nan, _} = a, _), do: a
  def fdiv(_, {:nan, _} = b), do: b
  def fdiv(a, b) when is_atom(a) and is_atom(b), do: @nan
  def fdiv(a, b) when is_atom(a), do: infinity(negative?(a) != negative?(b))
  def fdiv(a, b) when is_atom(b), do: if(negative?(a) == negative?(b), do: 0.0, else: -0.0)
  def fdiv(a, b) when b == 0, do: if(a == 0, do: @nan, else: infinity(negative?(a) != negative?(b)))
  def fdiv(a, b), do: finite(fn -> a / b end, if(negative?(a) == negative?(b), do: 1.0, else: -1.0))

  def frem({:nan, _} = a, _), do: a
  def frem(_, {:nan, _} = b), do: b
  def frem(a, b) when is_atom(a) or b == 0, do: @nan
  def frem(a, b) when is_atom(b), do: a
  def frem(a, b), do: :math.fmod(a, b)

  # the BEAM raises where the result is too large
  defp finite(f, sign) do
    f.()
  rescue
    ArithmeticError -> infinity(negative?(sign))
  end

  defp infinity(negative), do: if(negative, do: :neg_infinity, else: :infinity)
  defp negative?(v), do: f64bits(v) >= 0x8000000000000000

  def feq(a, b), do: ordered(a, b, &==/2)
  def fne(a, b), do: not feq(a, b)
  def flt(a, b), do: ordered(a, b, &</2)
  def fle(a, b), do: ordered(a, b, &<=/2)
  def fgt(a, b), do: ordered(a, b, &>/2)
  def fge(a, b), do: ordered(a, b, &>=/2)
  defp ordered({:nan, _}, _, _), do: false
  defp ordered(_, {:nan, _}, _), do: false
  defp ordered(a, b, f), do: f.(rank(a), rank(b))
  defp rank(:infinity), do: {1, 0.0}
  defp rank(:neg_infinity), do: {-1, 0.0}
  defp rank(v), do: {0, v}
end
)ELIXIR",
    };

    inline std::string runtime_of(std::string_view module, bool copy_bytes) {
        std::string text;
        for (auto part : elixir_runtime) {
            text += part;
        }
        auto replace = [&](std::string_view from, std::string_view to) {
            for (size_t at = 0; (at = text.find(from, at)) != std::string::npos; at += to.size()) {
                text.replace(at, from.size(), to);
            }
        };
        replace("@M@", module);
        replace("@COPY@", copy_bytes ? ":binary.copy(v)" : "v");
        return text;
    }

}  // namespace CODEGEN_NAMESPACE
