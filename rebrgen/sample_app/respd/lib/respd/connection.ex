defmodule Respd.Connection do
  @moduledoc """
  One client. The bytes of the socket go through Respd.Stream; each value that is complete is a command.
  `active: :once` lets the next bytes come only when these are answered.
  """
  use GenServer, restart: :temporary
  alias Respd.{Command, Stream, Value}

  def start_link(socket), do: GenServer.start_link(__MODULE__, socket)
  def ready(connection), do: GenServer.cast(connection, :ready)

  @impl true
  def init(socket), do: {:ok, %{socket: socket, stream: Stream.new(), channels: MapSet.new()}}

  @impl true
  def handle_cast(:ready, state), do: more(state)

  @impl true
  def handle_info({:tcp, socket, data}, %{socket: socket} = state) do
    {status, commands, stream} = Stream.feed(state.stream, data)
    {replies, state} = Enum.map_reduce(commands, %{state | stream: stream}, &Command.run/2)

    case status do
      :ok ->
        answer(replies, state)

      # what came after a wrong byte cannot be told apart any more
      {:error, message} ->
        :gen_tcp.send(socket, [replies, Value.encode({:error, "ERR Protocol error: " <> message})])
        {:stop, :normal, state}
    end
  end

  def handle_info({:published, channel, message}, state) do
    answer(Value.encode(["message", channel, message]), state, false)
  end

  def handle_info({:tcp_closed, _}, state), do: {:stop, :normal, state}
  def handle_info({:tcp_error, _, _}, state), do: {:stop, :normal, state}

  @impl true
  def terminate(_reason, state), do: :gen_tcp.close(state.socket)

  defp answer(replies, state, more? \\ true) do
    case :gen_tcp.send(state.socket, replies) do
      :ok when more? -> more(state)
      :ok -> {:noreply, state}
      {:error, _} -> {:stop, :normal, state}
    end
  end

  defp more(state) do
    case :inet.setopts(state.socket, active: :once) do
      :ok -> {:noreply, state}
      {:error, _} -> {:stop, :normal, state}
    end
  end
end
