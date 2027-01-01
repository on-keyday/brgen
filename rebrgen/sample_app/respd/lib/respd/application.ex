defmodule Respd.Application do
  @moduledoc false
  use Application

  @impl true
  def start(_type, _args) do
    # RESPD_PORT=0 takes a free port; Respd.port/0 tells which
    port = String.to_integer(System.get_env("RESPD_PORT", "0"))

    children = [
      Respd.Store,
      {Registry, keys: :duplicate, name: Respd.Channels},
      {DynamicSupervisor, name: Respd.Connections},
      {Respd.Listener, port: port}
    ]

    Supervisor.start_link(children, strategy: :rest_for_one, name: Respd.Supervisor)
  end
end
