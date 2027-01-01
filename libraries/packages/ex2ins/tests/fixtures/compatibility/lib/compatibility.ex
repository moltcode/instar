# SPDX-License-Identifier: MIT
defmodule Compatibility do
  import Ecto.Query, only: [from: 2, where: 3]

  def parse(value, base), do: Integer.parse(value, base)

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
    from(entry in "entries", where: entry.id == ^id)
    |> where([entry], entry.group_id in ^groups)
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
