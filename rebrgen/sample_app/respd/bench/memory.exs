# mix run bench/memory.exs: what stays in memory if a small part of each packet of 64 KiB is kept
alias Respd.{Stream, Value}
packets = 1000
tail = Value.encode(:binary.copy("x", 65_536))

for size <- [10, 64, 65, 200], {name, keep} <- [{"as decoded", & &1}, {":binary.copy", &:binary.copy/1}] do
  :erlang.garbage_collect()
  before = :erlang.memory(:binary)

  kept =
    for n <- 1..packets do
      small = String.pad_leading("#{n}", size, "0")
      {:ok, [value, _], _} = Stream.feed(Stream.new(), IO.iodata_to_binary([Value.encode(small), tail]))
      keep.(value)
    end

  :erlang.garbage_collect()
  kib = div(:erlang.memory(:binary) - before, 1024)
  IO.puts("#{length(kept)} values of #{size} bytes, #{name}: #{kib} KiB")
end
