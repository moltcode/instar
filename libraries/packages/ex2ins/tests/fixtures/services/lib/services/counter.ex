# SPDX-License-Identifier: MIT
defmodule Services.Counter do
  use GenServer

  def start_link(initial), do: GenServer.start_link(__MODULE__, initial, name: :counter)
  def init(value), do: {:ok, value}
  def handle_call(:read, _from, value), do: {:reply, value, value}
  def handle_cast({:add, amount}, value), do: {:noreply, value + amount}

  def run() do
    {:ok, server} = start_link(6)
    :ok = GenServer.cast(server, {:add, 3})
    value = GenServer.call(:counter, :read)
    :ok = GenServer.stop(server)
    value
  end
end
