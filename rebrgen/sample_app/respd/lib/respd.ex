defmodule Respd do
  @moduledoc "A small server that speaks the protocol of Redis (RESP2)."

  @doc "The port the server listens on"
  def port, do: Respd.Listener.port()
end
