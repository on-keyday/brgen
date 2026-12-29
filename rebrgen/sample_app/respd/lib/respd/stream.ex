defmodule Respd.Stream do
  @moduledoc """
  Makes values of the bytes of a stream, which can end anywhere.

  The decode of the generated code starts at the first byte each time. For a value of a few bytes that is
  what `whole/1` does: decode, and on `:short_input` keep the bytes and try again when the bytes that the
  error asks for are there. An
  array would be decoded from its start for every packet, so its elements are decoded one at a time here,
  and the arrays that are open are kept in a stack.
  """
  alias Respd.{Resp, Value}
  alias Respd.Resp.{RespLine, RespValue}

  # Of one element. The error tells how many bytes are missing, so what is longer is refused at once
  @max_bytes 64 * 1024 * 1024
  @max_items 1024 * 1024
  @max_depth 32

  # open: {the number of elements that are missing, those that are there, the last one first}
  # size: with fewer bytes than this in rest there is no value
  defstruct rest: <<>>, open: [], size: 0

  def new, do: %__MODULE__{}

  @doc "Gives the values that are complete now. After an error the stream cannot go on."
  @spec feed(%__MODULE__{}, binary) :: {:ok | {:error, String.t()}, [Value.t()], %__MODULE__{}}
  def feed(%__MODULE__{} = stream, data) do
    stream = %{stream | rest: stream.rest <> data}
    if byte_size(stream.rest) < stream.size, do: {:ok, [], stream}, else: values(stream, [])
  end

  defp values(stream, done) do
    case next(stream.rest, stream.open) do
      {:value, value, rest, open} -> values(%{stream | rest: rest, open: open}, [value | done])
      {:more, size, _, _} when size > @max_bytes -> {{:error, "too long"}, Enum.reverse(done), stream}
      {:more, size, rest, open} -> {:ok, Enum.reverse(done), %{stream | rest: rest, open: open, size: size}}
      {:error, message} -> {{:error, message}, Enum.reverse(done), stream}
    end
  end

  defp next(<<>>, open), do: {:more, 1, <<>>, open}

  defp next(<<?*, line::binary>> = data, open) do
    # the same checks as those of RespArray, which would read the elements, too
    with {:ok, %RespLine{data: count}, rest} <- RespLine.decode(line),
         {:length, true} <- {:length, Resp.isLength(count)} do
      case Resp.parseDecimal(count) do
        -1 -> put(nil, rest, open)
        0 -> put([], rest, open)
        n when n > @max_items -> {:error, "too many elements"}
        _ when length(open) >= @max_depth -> {:error, "too many arrays in arrays"}
        n -> next(rest, [{n, []} | open])
      end
    else
      {:error, %{kind: :short_input, needed: n}} -> {:more, byte_size(data) + n, data, open}
      {:error, e} -> {:error, e.message}
      {:length, false} -> {:error, "the length of an array is not a number"}
    end
  end

  defp next(data, open) do
    case whole(data) do
      {:ok, value, rest} -> put(value, rest, open)
      {:more, n} -> {:more, byte_size(data) + n, data, open}
      {:error, message} -> {:error, message}
    end
  end

  defp put(value, rest, []), do: {:value, value, rest, []}
  defp put(value, rest, [{1, items} | open]), do: put(Enum.reverse([value | items]), rest, open)
  defp put(value, rest, [{n, items} | open]), do: next(rest, [{n - 1, [value | items]} | open])

  @doc "One value from its first byte, or {:more, n} if at least n bytes are missing"
  def whole(data) do
    case RespValue.decode(data) do
      {:ok, value, rest} -> {:ok, Value.from(value), rest}
      {:error, %{kind: :short_input, needed: n}} -> {:more, n}
      {:error, e} -> {:error, e.message}
    end
  end
end
