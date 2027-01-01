# SPDX-License-Identifier: MIT
defmodule Services.Channel do
  use Phoenix.Channel

  def join("public", payload, socket) do
    :ok = Phoenix.PubSub.subscribe(:bus, "updates")
    {:ok, payload, socket}
  end

  def handle_in("echo", payload, socket) do
    :ok = broadcast(socket, "echoed", payload)
    {:reply, {:ok, payload}, socket}
  end

  def pubsub() do
    {:ok, :bus} = Phoenix.PubSub.start_link(name: :bus)
    :ok = Phoenix.PubSub.broadcast(:bus, "updates", %{status: :ok})
    Phoenix.PubSub.stop(:bus)
  end
end
