# SPDX-License-Identifier: MIT
defmodule Services do
  alias Ecto.Changeset
  alias Services.{Item, Repo}

  def changeset(params) do
    %Item{}
    |> Changeset.cast(params, [:name])
    |> Changeset.validate_required([:name])
    |> Changeset.validate_length(:name, min: 2)
  end

  def insert(params) do
    with {:ok, %Item{id: id}} <- Repo.insert(changeset(params)) do
      Repo.get(Item, id)
    end
  end

  def agent() do
    {:ok, agent} = Agent.start_link(fn -> 3 end)
    :ok = Agent.update(agent, &(&1 + 2))
    value = Agent.get(agent, &(&1 * 2))
    :ok = Agent.stop(agent)
    value
  end
end
