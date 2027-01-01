defmodule Respd.Store do
  @moduledoc "The keys. Reads go to the table; what changes a key goes through this process, one at a time."
  use GenServer

  @sweep_ms 1000

  def start_link(_), do: GenServer.start_link(__MODULE__, nil, name: __MODULE__)

  def get(key) do
    case :ets.lookup(__MODULE__, key) do
      [{_, value, expires}] -> if live?(expires), do: value
      [] -> nil
    end
  end

  @doc "seconds: nil for a key that stays"
  def set(key, value, seconds \\ nil), do: GenServer.call(__MODULE__, {:set, key, value, seconds})
  def delete(keys), do: GenServer.call(__MODULE__, {:delete, keys})
  def add(key, n), do: GenServer.call(__MODULE__, {:add, key, n})

  @impl true
  def init(_) do
    :ets.new(__MODULE__, [:named_table, :protected, read_concurrency: true])
    Process.send_after(self(), :sweep, @sweep_ms)
    {:ok, nil}
  end

  @impl true
  def handle_call({:set, key, value, seconds}, _from, state) do
    # A key and a value are a part of the bytes of a packet, which would stay in memory with them
    :ets.insert(__MODULE__, {:binary.copy(key), :binary.copy(value), seconds && now() + seconds * 1000})
    {:reply, :ok, state}
  end

  def handle_call({:delete, keys}, _from, state) do
    {:reply, Enum.count(keys, fn key -> get(key) != nil and :ets.delete(__MODULE__, key) end), state}
  end

  def handle_call({:add, key, n}, _from, state) do
    with {old, ""} <- Integer.parse(get(key) || "0"),
         new when new in -0x8000000000000000..0x7FFFFFFFFFFFFFFF <- old + n do
      if get(key),
        do: :ets.update_element(__MODULE__, key, {2, Integer.to_string(new)}),
        else: :ets.insert(__MODULE__, {:binary.copy(key), Integer.to_string(new), nil})

      {:reply, {:ok, new}, state}
    else
      _ -> {:reply, :error, state}
    end
  end

  @impl true
  def handle_info(:sweep, state) do
    :ets.select_delete(__MODULE__, [{{:_, :_, :"$1"}, [{:is_integer, :"$1"}, {:"=<", :"$1", now()}], [true]}])
    Process.send_after(self(), :sweep, @sweep_ms)
    {:noreply, state}
  end

  defp live?(expires), do: expires == nil or expires > now()
  defp now, do: System.monotonic_time(:millisecond)
end
