# SPDX-License-Identifier: MIT
defmodule Shared.Value do
  @spec increment(integer()) :: integer()
  def increment(value), do: value + 1

  def label(value), do: "value=#{value}"
end
