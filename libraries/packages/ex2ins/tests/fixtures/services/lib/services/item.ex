# SPDX-License-Identifier: MIT
defmodule Services.Item do
  use Ecto.Schema

  schema "items" do
    field :name, :string
  end
end
