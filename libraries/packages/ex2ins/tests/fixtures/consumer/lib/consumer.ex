# SPDX-License-Identifier: MIT
defmodule Consumer do
  alias Shared.Value, as: Source
  import Shared.Value, only: [label: 1]

  @spec evaluate(integer()) :: {integer(), String.t()}
  def evaluate(input), do: {Source.increment(input), label(input)}
end
