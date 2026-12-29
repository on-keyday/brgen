# Driver of the cross language test for ebm2elixir. See ../README.md for the protocol.
defmodule CrossDriver do
  @standard [:new, :encode, :encode_to_iodata, :__struct__]

  # A failure that the generated code found is a value; an exception is a crash.
  def run(module, data) do
    case module.decode(data) do
      {:ok, value, rest} ->
        result = %{"n" => byte_size(data) - byte_size(rest), "v" => members(value)}

        case module.encode(value) do
          {:ok, out} -> Map.merge(result, %{"s" => "ok", "o" => Base.encode16(out, case: :lower)})
          {:error, kind, message} -> Map.merge(result, %{"s" => "encode", "e" => "#{kind}: #{message}", "c" => false})
        end

      {:error, kind, message} ->
        %{"s" => "decode", "e" => "#{kind}: #{message}", "c" => false}
    end
  rescue
    e -> %{"s" => "crash", "e" => Exception.format(:error, e, __STACKTRACE__), "c" => true}
  end

  # The fields of a struct, and with "?" in front what its getters give: they exist also for the
  # members of a union, which are there already.
  defp members(%module{} = value) do
    out = fields(Map.from_struct(value), type_of(module), %{})

    for {name, 1} <- module.__info__(:functions), name not in @standard, not Map.has_key?(out, to_string(name)), reduce: out do
      out ->
        case getter(module, name, value) do
          nil -> out
          x when is_atom(x) and not is_boolean(x) -> out
          x -> Map.put(out, "?#{name}", dump(x, []))
        end
    end
  end

  defp getter(module, name, value) do
    apply(module, name, [value])
  rescue
    _ -> nil
  end

  # the fields of a map; those of the members of a union belong to the parent
  defp fields(map, types, out) do
    Enum.reduce(map, out, fn {key, value}, out ->
      type = Map.get(types, key, [])

      case value do
        nil -> out
        %{arm: arm} -> fields(Map.delete(value, :arm), arm_type(type, arm), out)
        _ -> Map.put(out, to_string(key), dump(value, type))
      end
    end)
  end

  defp dump(nil, _), do: nil
  defp dump(true, _), do: 1
  defp dump(false, _), do: 0
  defp dump(v, _) when is_integer(v), do: v
  defp dump(v, _) when is_float(v), do: "f:" <> Base.encode16(<<v::float-64>>, case: :lower)
  defp dump({:nan, _}, _), do: "f:nan"
  defp dump(v, _) when is_binary(v), do: :binary.bin_to_list(v)
  defp dump(v, type) when is_list(v), do: Enum.map(v, &dump(&1, element_type(type)))
  defp dump(%_{} = v, _), do: members(v)
  defp dump(%{arm: arm} = v, type), do: fields(Map.delete(v, :arm), arm_type(type, arm), %{})

  defp dump(v, type) when is_atom(v) do
    # a member of an enum: the module of the enum is in the type
    enums = for {:remote_type, _, [{:atom, _, m}, {:atom, _, :t}, []]} <- type, Code.ensure_loaded?(m), function_exported?(m, :to_int, 1), do: m

    case {enums, v} do
      {[enum | _], _} -> enum.to_int(v)
      {_, :infinity} -> "f:7ff0000000000000"
      {_, :neg_infinity} -> "f:fff0000000000000"
    end
  end

  # A type is the list of its alternatives. %{field => type} for that of a struct or of a map
  defp type_of(module) do
    with nil <- Process.get(module) do
      {:ok, types} = Code.Typespec.fetch_types(module)
      [t] = for {:type, {:t, t, []}} <- types, do: t
      t = map_fields(t)
      Process.put(module, t)
      t
    end
  end

  defp alternatives({:type, _, :union, all}), do: Enum.flat_map(all, &alternatives/1)
  defp alternatives(t), do: [t]

  defp map_fields({:type, _, :map, fields}) when is_list(fields) do
    for {:type, _, _, [{:atom, _, key}, t]} <- fields, into: %{}, do: {key, alternatives(t)}
  end

  defp map_fields(_), do: %{}

  defp arm_type(type, arm) do
    type |> Enum.map(&map_fields/1) |> Enum.find(%{}, &match?(%{arm: [{:atom, _, ^arm}]}, &1))
  end

  defp element_type(type) do
    Enum.flat_map(type, fn
      {:type, _, :list, [t]} -> alternatives(t)
      _ -> []
    end)
  end
end

[info, cases, start] = System.argv()
names = JSON.decode!(File.read!(info))["type_names"] || %{}

File.stream!(cases)
|> Stream.with_index()
|> Stream.drop(String.to_integer(start))
|> Enum.each(fn {line, i} ->
  {format, hex} =
    case String.split(String.trim_trailing(line, "\n"), "\t") do
      [format, hex] -> {format, hex}
      [format] -> {format, ""}
    end

  # a format inside another one is a module of the file
  name = names[format] || names[format |> String.split(".") |> List.last()]
  result = CrossDriver.run(Module.concat([name]), Base.decode16!(hex, case: :mixed))
  IO.puts(JSON.encode!(Map.put(result, "i", i)))
end)
