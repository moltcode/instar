# SPDX-License-Identifier: MIT
defmodule Catalog do
  alias Catalog.Item, as: Item
  import Catalog.Item, only: [inc: 1]

  @spec total(list()) :: integer()
  def total([]), do: 0
  def total([head | rest]) when is_integer(head), do: inc(head) + total(rest)

  def summarize(options \\ []) do
    options
    |> Keyword.get(:names, [" violet ", "  sage "])
    |> Enum.map(&Item.label/1)
    |> Enum.join(",")
  end

  def select(key) do
    with {:ok, [first | tail]} <- Map.fetch(%{names: [1, 2, 3]}, key),
         [second | _] <- tail do
      {:ok, first + second}
    else
      :error -> nil
      _ -> {:error, :empty}
    end
  end

  def flow(x) do
    result =
      case x do
        [head, second | rest] when is_integer(head) ->
          cond do
            second == 2 -> [head | rest]
            true -> []
          end

        %{count: count} when count > 0 ->
          %Item{count: count}

        _ ->
          unless x, do: false, else: "unknown"
      end

    result
  end

  def record(), do: Item.label(%Item{count: 4}, "item")
  def map_lookup(), do: Map.get(%{:name => "atom", "name" => "binary"}, "name")
  def numeric(), do: 2 + 1.25
  def malformed_json(), do: Jason.decode("{")
  def match_nested({:ok, val = [_, _]}), do: val
  def match_nested(_), do: nil
  def pinned(x, list), do: case(list, do: ([^x | _] -> true; _ -> false))

  def bind_values(input) do
    %Item{name: name} = input
    name = String.trim(name)
    name
  end

  def native_paths(), do: Path.join(["top", "middle", "last"])
  def regex_match(value), do: Regex.match?(~r/^violet$/i, value)

  defmodule Inner do
    def nested(), do: Catalog.Item.inc(10, 3)
  end

  def nested(), do: Inner.nested()
  def apply_to(items, callback), do: Enum.map(items, callback)
  def callbacks() do
    suffix = 2
    callback = fn
      0 -> :zero
      number -> number + suffix
    end
    {callback.(0), apply_to([1, 2], callback)}
  end

  def comprehension() do
    for x <- [1, 2, 3], x > 1, y <- [1, 2], do: x * y
  end

  defp prefix(), do: "value"
  def bare_call(), do: prefix() <> ": " <> to_string(2)
  def unsigned(x), do: with(y = x + 1, true <- y > 0, do: y)

  def division(), do: Enum.map([4, 8], &(&1 / 2))
  def binary(), do: Base.encode64(<<255, 0, "A">>)
  def quoted(), do: "literal {braces}"
end
