# SPDX-License-Identifier: MIT
defmodule Services.Supervisor do
  use Supervisor
  alias Services.Counter

  def start_link(initial), do: Supervisor.start_link(__MODULE__, initial, name: :supervisor)
  def init(initial), do: Supervisor.init([{Counter, initial}], strategy: :one_for_one)

  def run() do
    {:ok, supervisor} = start_link(10)
    value = GenServer.call(:counter, :read)
    :ok = Supervisor.stop(supervisor)
    value
  end
end
