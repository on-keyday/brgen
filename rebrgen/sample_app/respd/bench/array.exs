# mix run bench/array.exs [elements ..]: one array that comes in packets of 1 KiB, decoded from its start for each
# packet, and element by element (Respd.Stream). CPU time, as the wall time depends on what else runs.
sizes =
  case Enum.map(System.argv(), &String.to_integer/1) do
    [] -> [6250, 12_500, 25_000]
    sizes -> sizes
  end

packet = 1024

alias Respd.{Stream, Value}

cpu = fn f ->
  :erlang.garbage_collect()
  {before, _} = :erlang.statistics(:runtime)
  result = f.()
  {elem(:erlang.statistics(:runtime), 0) - before, result}
end

split = fn split, data ->
  case data do
    <<part::binary-size(^packet), rest::binary>> -> [part | split.(split, rest)]
    rest -> [rest]
  end
end

from_the_start = fn parts ->
  Enum.reduce(parts, <<>>, fn part, bytes ->
    bytes = bytes <> part

    case Stream.whole(bytes) do
      {:ok, value, _} -> value
      {:more, _} -> bytes
    end
  end)
end

by_element = fn parts ->
  Enum.reduce(parts, Stream.new(), fn part, stream ->
    case Stream.feed(stream, part) do
      {:ok, [value], _} -> value
      {:ok, [], stream} -> stream
    end
  end)
end

for n <- sizes do
  value = List.duplicate("hello", n)
  {encode, data} = cpu.(fn -> IO.iodata_to_binary(Value.encode(value)) end)
  parts = split.(split, data)
  {once, {:ok, ^value, ""}} = cpu.(fn -> Stream.whole(data) end)
  {element, ^value} = cpu.(fn -> by_element.(parts) end)

  IO.write(
    "#{n} elements, #{length(parts)} packets: encode #{encode} ms, decode at once #{once} ms, by element #{element} ms, "
  )

  {start, ^value} = cpu.(fn -> from_the_start.(parts) end)
  IO.puts("from the start each time #{start} ms")
end
