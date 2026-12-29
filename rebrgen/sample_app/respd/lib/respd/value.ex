defmodule Respd.Value do
  @moduledoc """
  Between the structs of the generated code and plain terms:

      "text" | nil      a bulk string
      {:ok, "text"}     a simple string
      {:error, "text"}  an error
      12                an integer
      [..]              an array
  """
  alias Respd.Resp.{RespArray, RespBulkString, RespError, RespInteger, RespLine, RespSimpleString, RespValue}

  @type t :: binary | nil | {:ok, binary} | {:error, binary} | integer | [t]

  @spec from(%RespValue{}) :: t
  def from(%RespValue{marker: ?+} = v), do: {:ok, RespValue.simple_string(v).body.data}
  def from(%RespValue{marker: ?-} = v), do: {:error, RespValue.error_msg(v).body.data}
  def from(%RespValue{marker: ?:} = v), do: RespInteger.value(RespValue.integer(v))
  def from(%RespValue{marker: ?$} = v), do: RespBulkString.data(RespValue.bulk_string(v))

  def from(%RespValue{marker: ?*} = v) do
    items = RespArray.items(RespValue.array(v))
    items && Enum.map(items, &from/1)
  end

  @spec to(t) :: %RespValue{}
  def to(nil), do: RespValue.set_bulk_string(%RespValue{marker: ?$}, %RespBulkString{length_line: line("-1")})
  def to({:ok, text}), do: RespValue.set_simple_string(%RespValue{marker: ?+}, %RespSimpleString{body: line(text)})
  def to({:error, text}), do: RespValue.set_error_msg(%RespValue{marker: ?-}, %RespError{body: line(text)})

  def to(n) when is_integer(n),
    do: RespValue.set_integer(%RespValue{marker: ?:}, %RespInteger{body: line(Integer.to_string(n))})

  def to(data) when is_binary(data) do
    bulk = RespBulkString.set_data(%RespBulkString{length_line: line(Integer.to_string(byte_size(data)))}, data)
    RespValue.set_bulk_string(%RespValue{marker: ?$}, bulk)
  end

  def to(items) when is_list(items) do
    array = %RespArray{count_line: line(Integer.to_string(length(items)))}
    RespValue.set_array(%RespValue{marker: ?*}, RespArray.set_items(array, Enum.map(items, &to/1)))
  end

  @doc "The bytes as an iodata"
  @spec encode(t) :: iodata
  def encode(value) do
    {:ok, data} = RespValue.encode_to_iodata(to(value))
    data
  end

  defp line(text), do: %RespLine{data: text}
end
