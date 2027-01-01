defmodule Respd.Listener do
  @moduledoc "Opens the port and starts a Respd.Connection for each client."
  use GenServer
  require Logger

  def start_link(options), do: GenServer.start_link(__MODULE__, options, name: __MODULE__)
  def port, do: GenServer.call(__MODULE__, :port)

  @impl true
  def init(options) do
    listen = [:binary, active: false, reuseaddr: true, nodelay: true, backlog: 128, ip: {127, 0, 0, 1}]

    with {:ok, listener} <- :gen_tcp.listen(options[:port], listen),
         {:ok, port} <- :inet.port(listener) do
      {:ok, _} = Task.start_link(fn -> accept(listener) end)
      Logger.info("respd listens on 127.0.0.1:#{port}")
      {:ok, port}
    else
      {:error, reason} -> {:stop, reason}
    end
  end

  @impl true
  def handle_call(:port, _from, port), do: {:reply, port, port}

  defp accept(listener) do
    {:ok, socket} = :gen_tcp.accept(listener)
    {:ok, connection} = DynamicSupervisor.start_child(Respd.Connections, {Respd.Connection, socket})

    # the client can be gone already: the connection then ends by itself
    case :gen_tcp.controlling_process(socket, connection) do
      :ok -> Respd.Connection.ready(connection)
      {:error, _} -> DynamicSupervisor.terminate_child(Respd.Connections, connection)
    end

    accept(listener)
  end
end
