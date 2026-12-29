defmodule Respd.ServerTest do
  use ExUnit.Case, async: true
  alias Respd.{Stream, Value}

  setup do
    {:ok, client: connect()}
  end

  defp connect do
    {:ok, socket} = :gen_tcp.connect({127, 0, 0, 1}, Respd.port(), [:binary, active: false, nodelay: true])
    socket
  end

  defp send_commands(socket, commands), do: :ok = :gen_tcp.send(socket, Enum.map(commands, &Value.encode/1))

  # n values of the server
  defp receive_values(socket, n, stream \\ Stream.new(), values \\ [])
  defp receive_values(_, n, _, values) when length(values) >= n, do: values

  defp receive_values(socket, n, stream, values) do
    {:ok, data} = :gen_tcp.recv(socket, 0, 5000)
    {:ok, new, stream} = Stream.feed(stream, data)
    receive_values(socket, n, stream, values ++ new)
  end

  defp ask(socket, command) do
    send_commands(socket, [command])
    [answer] = receive_values(socket, 1)
    answer
  end

  test "the commands", %{client: c} do
    assert ask(c, ["PING"]) == {:ok, "PONG"}
    assert ask(c, ["echo", "a\r\nb"]) == "a\r\nb"
    assert ask(c, ["GET", "commands:a"]) == nil
    assert ask(c, ["SET", "commands:a", "1"]) == {:ok, "OK"}
    assert ask(c, ["INCR", "commands:a"]) == 2
    assert ask(c, ["DECR", "commands:b"]) == -1
    assert ask(c, ["MGET", "commands:a", "commands:none", "commands:b"]) == ["2", nil, "-1"]
    assert ask(c, ["DEL", "commands:a", "commands:none", "commands:b"]) == 2
    assert {:error, "ERR wrong number" <> _} = ask(c, ["GET"])
    assert {:error, "ERR unknown command" <> _} = ask(c, ["NO\r\nPE"])
    assert {:error, "ERR Protocol error" <> _} = ask(c, [1])
    assert ask(c, ["SET", "commands:text", "x"]) == {:ok, "OK"}
    assert {:error, "ERR value is not" <> _} = ask(c, ["INCR", "commands:text"])
    assert ask(c, ["PING"]) == {:ok, "PONG"}
  end

  test "a key that expires", %{client: c} do
    assert ask(c, ["SET", "expires", "v", "EX", "1"]) == {:ok, "OK"}
    assert ask(c, ["GET", "expires"]) == "v"
    Process.sleep(1100)
    assert ask(c, ["GET", "expires"]) == nil
    assert {:error, "ERR invalid expire" <> _} = ask(c, ["SET", "expires", "v", "EX", "0"])
  end

  test "a pipeline, byte by byte and in one packet", %{client: c} do
    commands = for n <- 1..20, do: ["ECHO", "#{n}"]
    expected = for n <- 1..20, do: "#{n}"
    send_commands(c, commands)
    assert receive_values(c, 20) == expected
    for <<byte <- IO.iodata_to_binary(Enum.map(commands, &Value.encode/1))>>, do: :ok = :gen_tcp.send(c, <<byte>>)
    assert receive_values(c, 20) == expected
  end

  test "a value of 5 MB", %{client: c} do
    value = :binary.copy(<<0, 13, 10, 255, 7>>, 1_000_000)
    assert ask(c, ["SET", "big", value]) == {:ok, "OK"}
    assert ask(c, ["GET", "big"]) == value
  end

  test "a wrong byte ends the connection, and only this one", %{client: c} do
    other = connect()
    :ok = :gen_tcp.send(c, [Value.encode(["PING"]), "?"])
    assert [{:ok, "PONG"}, {:error, "ERR Protocol error" <> _}] = receive_values(c, 2)
    assert {:error, :closed} = :gen_tcp.recv(c, 0, 5000)
    assert ask(other, ["PING"]) == {:ok, "PONG"}
  end

  test "subscribe and publish", %{client: c} do
    publisher = connect()
    assert ask(publisher, ["PUBLISH", "news", "nobody"]) == 0
    assert ask(c, ["SUBSCRIBE", "news"]) == ["subscribe", "news", 1]
    assert ask(publisher, ["PUBLISH", "news", "hello"]) == 1
    assert receive_values(c, 1) == [["message", "news", "hello"]]
    assert ask(c, ["UNSUBSCRIBE"]) == ["unsubscribe", "news", 0]
    assert ask(publisher, ["PUBLISH", "news", "nobody"]) == 0
  end
end
