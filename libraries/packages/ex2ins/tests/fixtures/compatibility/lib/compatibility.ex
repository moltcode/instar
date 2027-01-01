# SPDX-License-Identifier: MIT
defmodule Compatibility do
  import Ecto.Query, only: [from: 2, where: 3]

  def parse(value, base), do: Integer.parse(value, base)

  def utf8, do: "café, 雪, 🦋"

  def clock do
    now = DateTime.utc_now()
    {now.year, DateTime.to_iso8601(now)}
  end

  def match_value(expected, value) do
    match?(%{id: ^expected, count: count} when count > 1, value)
  end

  def matches_only_strict_types do
    set = MapSet.new([1, 1.0, 1, 2])
    picked = MapSet.filter(set, &(&1 > 1))
    {MapSet.size(set), MapSet.to_list(picked), Enum.member?(set, 1.0)}
  end

  def selected(id, groups) do
    from(entry in "entries", where: entry.id == ^id and is_nil(entry.deleted_at))
    |> where([entry], entry.group_id in ^groups)
  end

  def with_else(result) do
    with {:ok, number} when number > 0 <- result,
         next = number + 1,
         true <- rem(next, 2) == 0 do
      {:picked, next}
    else
      false -> :odd
      {:ok, _} -> :nonpositive
      {:error, reason} -> reason
    end
  end

  def collect(rows, group) do
    for {^group, key, value} when value > 1 <- rows,
        value < 10,
        into: %{} do
      {Atom.to_string(key), value}
    end
  end

  def reduce(rows) do
    for number <- rows, doubled = number * 2, doubled > 2, reduce: 0 do
      total -> total + doubled
    end
  end

  def stdlib(path) do
    name = Path.basename(path) |> String.trim() |> String.downcase()
    contents = File.read!(path)
    index = Map.new(Enum.with_index(String.split(contents, ",", trim: true)))
    {name, Map.get(index, "two"), System.get_env("EX2INS_FIXTURE_MISSING", "fallback")}
  end

  def decode(source) do
    try do
      Jason.decode!(source)
    rescue
      _error in Jason.DecodeError -> :invalid_json
    else
      %{"answer" => value} -> {:answer, value}
    end
  end

  def raise_message do
    raise "fixture"
  rescue
    exception in RuntimeError -> exception.message
  end

  def decode_file(path, marker) do
    try do
      File.read!(path)
    rescue
      _error in File.Error -> :missing
    else
      contents -> {:read, contents}
    after
      File.write!(marker, "cleaned")
    end
  end

  def fail_with_cleanup(marker) do
    try do
      raise "expected failure"
    after
      File.write!(marker, "cleaned")
    end
  end

  def nested_value, do: "outer"

  def collision do
    {nested_value(), Compatibility.Nested.value()}
  end

  defmodule Nested do
    def value, do: "inner"
  end

  defmodule Worker do
    use GenServer

    def init(initial) do
      send(self(), {:add, 2})
      {:ok, initial}
    end

    def handle_info({:add, count}, value), do: {:noreply, value + count}
    def handle_call(:total, _request, value), do: {:reply, value, value}
  end

  def actor_total do
    {:ok, worker} = GenServer.start_link(Compatibility.Worker, 3)
    total = GenServer.call(worker, :total)
    GenServer.stop(worker)
    total
  end
end
