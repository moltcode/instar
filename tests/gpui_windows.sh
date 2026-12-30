#!/bin/sh
# Requires a desktop session, or an X server on Linux.
set -eu
cd "$(dirname "$0")/.."
work=$(mktemp -d "$PWD/bin/gpui-windows.XXXXXXXX")
trap 'rm -rf "$work"' EXIT
trap 'exit 1' HUP INT TERM
mkdir "$work/src"
cat > "$work/instar.toml" <<'MANIFEST'
[package]
name = "gpui_windows"
version = "0.1.0"

[dependencies]
gpui = { path = "../../libraries/packages/gpui" }
ui = { path = "../../libraries/packages/ui" }
MANIFEST
cat > "$work/src/main.ins" <<'INSTAR'
import gpui

struct Panel
  name: String
  rendered: Ref<Bool>

impl gpui::Render for Panel
  fn render(self, cx: gpui::Context) -> gpui::AnyElement
    assert(cx.window() != None)
    self.rendered.set(true)
    gpui::label(self.name).into_any_element()

fn close_windows(app: gpui::App, main_drawn: Ref<Bool>, child_drawn: Ref<Bool>) -> Unit
  assert(main_drawn.get() and child_drawn.get())
  let windows = app.window_handles()
  assert(windows.len() == 2 and windows[0].id != windows[1].id)
  app.quit()

fn next_turn(app: gpui::App, main_drawn: Ref<Bool>, child_drawn: Ref<Bool>) -> Unit
  let _ = app.spawn_task(|async_app| async_app.update(|cx| close_windows(cx, main_drawn, child_drawn)))

fn main() -> Unit
  let main_drawn = Ref::new(false)
  let child_drawn = Ref::new(false)
  let app = gpui::app(Panel { name: "Main", rendered: main_drawn })
  let child = app.open_window(gpui::window_options("Inspector", 220, 160),
    |window, cx| Panel { name: "Inspector", rendered: child_drawn })
  let _ = match child.into_any().snapshot()
    Some(window) =>
      window.spawn_task(app, child.into_any(), |cx| {
        let start = cx.background_executor().now()
        assert(cx.background_executor().now() >= start)
      })
    None => panic("missing inspector window before starting the event loop")
  let _ = app.spawn_task(|async_app| async_app.update(|cx| next_turn(cx, main_drawn, child_drawn)))
  match app.run(gpui::window_options("Main", 360, 240))
    Ok(_) => ()
    Err(reason) => panic(reason)
  assert(child.into_any().snapshot() == None and app.window_handles().len() == 0)
  print("PASS two native GPUI windows opened, presented and closed")
INSTAR
./instar pkg sync "$work"
./instar build "$work" -o "$work/windows"
"$work/windows"
