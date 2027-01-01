# SPDX-License-Identifier: MIT
defmodule Catalog.Item do
  defstruct name: "unknown", count: 0

  @spec inc(integer(), integer()) :: integer()
  def inc(value, amount \\ 2), do: value + amount

  def label(%__MODULE__{name: name}, prefix) do
    "#{prefix}: #{name}"
  end

  def label(name), do: String.trim(name)
end
