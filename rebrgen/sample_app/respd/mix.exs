defmodule Mix.Tasks.Compile.Bgn do
  @moduledoc "Makes gen/redis_resp.ex of the .bgn. EBM_TOOL_DIR has ebmgen and ebm2elixir (default: rebrgen/tool)."
  use Mix.Task.Compiler

  @source "../../../example/net_app/redis_resp.bgn"
  @target "gen/redis_resp.ex"

  @impl true
  def run(_args) do
    tools = Path.expand(System.get_env("EBM_TOOL_DIR", "../../tool"))
    ebmgen = Path.join(tools, "ebmgen")
    ebm2elixir = Path.join(tools, "ebm2elixir")

    if Mix.Utils.stale?([@source, ebmgen, ebm2elixir, "mix.exs"], [@target]) do
      File.mkdir_p!("gen")
      libraries = Enum.join([tools, Path.expand("../../../tool"), System.get_env("LD_LIBRARY_PATH", "")], ":")
      ebm = Path.rootname(@target) <> ".ebm"
      tool!(ebmgen, ["-i", @source, "-o", ebm], libraries)
      tool!(ebm2elixir, ["-i", ebm, "-o", @target, "--module-name", "Respd.Resp"], libraries)
      {:ok, []}
    else
      {:noop, []}
    end
  end

  defp tool!(path, args, libraries) do
    case System.cmd(path, args, stderr_to_stdout: true, env: [{"LD_LIBRARY_PATH", libraries}]) do
      {_, 0} -> :ok
      {text, status} -> Mix.raise("#{path} failed (#{status}):\n#{text}")
    end
  end
end

defmodule Respd.MixProject do
  use Mix.Project

  def project do
    [
      app: :respd,
      version: "0.1.0",
      elixir: "~> 1.18",
      elixirc_paths: ["lib", "gen"],
      compilers: [:bgn | Mix.compilers()],
      deps: []
    ]
  end

  def application, do: [extra_applications: [:logger], mod: {Respd.Application, []}]
end
