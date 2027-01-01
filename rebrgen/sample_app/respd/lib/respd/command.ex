defmodule Respd.Command do
  @moduledoc "Runs one command of a connection and gives the bytes of the answer."
  alias Respd.{Store, Value}

  @not_integer {:error, "ERR value is not an integer or out of range"}

  @spec run(Value.t(), map) :: {iodata, map}
  def run([name | args] = command, state) when is_binary(name) do
    if Enum.all?(command, &is_binary/1),
      do: command(String.upcase(name, :ascii), args, state),
      else: reply({:error, "ERR Protocol error: a command is an array of bulk strings"}, state)
  end

  def run(_, state), do: reply({:error, "ERR Protocol error: a command is an array of bulk strings"}, state)

  defp command("SUBSCRIBE", [_ | _] = channels, state) do
    Enum.map_reduce(channels, state, fn channel, state ->
      channel = :binary.copy(channel)

      unless channel in state.channels,
        do: {:ok, _} = Registry.register(Respd.Channels, channel, nil)

      state = %{state | channels: MapSet.put(state.channels, channel)}
      reply(["subscribe", channel, MapSet.size(state.channels)], state)
    end)
  end

  defp command("UNSUBSCRIBE", channels, state) do
    channels = if channels == [], do: Enum.to_list(state.channels), else: channels

    if channels == [] do
      reply(["unsubscribe", nil, 0], state)
    else
      Enum.map_reduce(channels, state, fn channel, state ->
        Registry.unregister(Respd.Channels, channel)
        state = %{state | channels: MapSet.delete(state.channels, channel)}
        reply(["unsubscribe", channel, MapSet.size(state.channels)], state)
      end)
    end
  end

  defp command(name, args, state), do: reply(answer(name, args), state)

  defp reply(value, state), do: {Value.encode(value), state}

  defp answer("PING", []), do: {:ok, "PONG"}
  defp answer("PING", [text]), do: text
  defp answer("ECHO", [text]), do: text
  defp answer("GET", [key]), do: Store.get(key)
  defp answer("MGET", [_ | _] = keys), do: Enum.map(keys, &Store.get/1)
  defp answer("DEL", [_ | _] = keys), do: Store.delete(keys)
  defp answer("INCR", [key]), do: add(key, 1)
  defp answer("DECR", [key]), do: add(key, -1)

  defp answer("SET", [key, value]) do
    Store.set(key, value)
    {:ok, "OK"}
  end

  defp answer("SET", [key, value, option, seconds]) do
    with "EX" <- String.upcase(option, :ascii),
         {n, ""} when n > 0 <- Integer.parse(seconds) do
      Store.set(key, value, n)
      {:ok, "OK"}
    else
      {_, _} -> {:error, "ERR invalid expire time in 'set' command"}
      :error -> @not_integer
      _ -> {:error, "ERR syntax error"}
    end
  end

  defp answer("PUBLISH", [channel, message]) do
    # the subscriber keeps the message in its mailbox, not the whole packet
    message = :binary.copy(message)
    subscribers = Registry.lookup(Respd.Channels, channel)
    Enum.each(subscribers, fn {pid, _} -> send(pid, {:published, channel, message}) end)
    length(subscribers)
  end

  defp answer(name, _) when name in ~w(PING ECHO GET MGET DEL INCR DECR SET PUBLISH SUBSCRIBE),
    do: {:error, "ERR wrong number of arguments for '#{String.downcase(name, :ascii)}' command"}

  # an error is one line: the name comes from the client and can have a CR or LF in it
  defp answer(name, _), do: {:error, "ERR unknown command #{inspect(binary_slice(name, 0, 64))}"}

  defp add(key, n) do
    case Store.add(key, n) do
      {:ok, value} -> value
      :error -> @not_integer
    end
  end
end
