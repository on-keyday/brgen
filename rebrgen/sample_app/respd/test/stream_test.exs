defmodule Respd.StreamTest do
  use ExUnit.Case, async: true
  alias Respd.{Stream, Value}

  defp bytes(value), do: IO.iodata_to_binary(Value.encode(value))

  # the values, and the status at the end
  defp feed_in(data, size) do
    parts = for <<part::binary-size(^size) <- data>>, do: part
    parts = parts ++ [binary_part(data, div(byte_size(data), size) * size, rem(byte_size(data), size))]

    Enum.reduce_while(parts, {:ok, [], Stream.new()}, fn part, {_, values, stream} ->
      {status, new, stream} = Stream.feed(stream, part)
      {if(status == :ok, do: :cont, else: :halt), {status, values ++ new, stream}}
    end)
  end

  @values ["", "abc", nil, {:ok, "PONG"}, {:error, "ERR x"}, 0, -12, [], ["GET", "k"]] ++
            [[1, ["a", [nil, []], {:ok, "b"}], "c\r\nd"], "*3\r\n", 0x7FFFFFFFFFFFFFFF]

  test "values cut at every place" do
    data = Enum.map_join(@values, &bytes/1)
    for size <- 1..byte_size(data), do: assert({:ok, @values, %{rest: "", open: []}} = feed_in(data, size))
  end

  test "the same as the decode of the whole value" do
    for value <- @values, do: assert({:ok, ^value, "rest"} = Stream.whole(bytes(value) <> "rest"))
  end

  test "what is wrong is an error and not a wait" do
    for {data, before} <- [
          {"?", []},
          {"+OK\r\n!", [{:ok, "OK"}]},
          {"$x\r\n", []},
          {"$-2\r\n", []},
          {"*-2\r\n", []},
          {"*+1\r\n", []},
          {":1x\r\n", []},
          {"$1\r\nabc", []},
          {"*2\r\n$1\r\na\r\n?", []},
          {"*99999999999\r\n", []},
          {"$99999999999\r\n", []},
          {String.duplicate("*1\r\n", 40), []}
        ],
        size <- [1, 3, 1000] do
      assert {{:error, message}, ^before, _} = feed_in(data, size)
      assert message != ""
    end
  end

  test "an array that is not complete keeps only the bytes of the element that is not" do
    assert {:ok, [], %{rest: "$5\r\nab", open: [{1, ["x"]}]}} = Stream.feed(Stream.new(), "*2\r\n$1\r\nx\r\n$5\r\nab")
  end

  test "a long value is decoded again only when all of it is there" do
    {:ok, [], stream} = Stream.feed(Stream.new(), "$100\r\nab")
    assert stream.size == 106
    {:ok, [], stream} = Stream.feed(stream, String.duplicate("x", 98))
    # the CR LF is a read of its own
    assert stream.size == 108
    {:ok, [], stream} = Stream.feed(stream, "\r")
    assert {:ok, ["ab" <> _], %{rest: ""}} = Stream.feed(stream, "\n")
  end
end
