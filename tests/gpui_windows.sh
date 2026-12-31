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
import std::list
import std::option

struct Panel
  name: String
  rendered: Ref<Int>

impl gpui::Render for Panel
  fn render(self, cx: gpui::Context) -> gpui::AnyElement
    let window = cx.window().unwrap_or_else(|| panic("missing render window"))
    let id: gpui::WindowId = window.window_handle().window_id()
    assert(cx.as_app().windows().any(|open| open.window_id() == id))
    let state: gpui::Entity<String> = window.use_keyed_state(gpui::element_id("panel"), cx.as_app(), |_window, _cx| {
      assert(self.rendered.get() == 0)
      return self.name
    })
    assert(state.read() == self.name)
    let name = gpui::SharedString::from(self.name)
    if self.rendered.get() == 0 { window.request_animation_frame() }
    self.rendered.update(|count| count + 1)
    gpui::div().absolute().top(gpui::px(0.0)).max_w(gpui::px(200.0))
      .ml(gpui::px(1.0)).mb(gpui::px(1.0)).pl(gpui::px(2.0))
      .border_b_1().border_t_1().opacity(0.9).line_clamp(2).truncate().items_baseline().overflow_x_scroll()
      .tooltip(|window, app| gpui::any_view(self))
      .map(|node| node.id(gpui::element_id(name)))
      .absolute().top(gpui::px(0.0)).max_w(gpui::px(180.0))
      .ml(gpui::px(1.0)).mb(gpui::px(1.0)).pl(gpui::px(2.0))
      .border_b_1().border_t_1().opacity(0.8).truncate().line_clamp(2).items_baseline().overflow_x_scroll()
      .tooltip(|window, app| gpui::any_view(self))
      .map(|node| node.child(name).into_any_element())

struct Refresh {}

impl gpui::Action for Refresh
  fn action_id(self) -> String
    "refresh"

fn close_windows(app: gpui::App, main_drawn: Ref<Int>, child_drawn: Ref<Int>, main_before: Int, child_before: Int) -> Unit
  assert(main_drawn.get() > main_before and child_drawn.get() > child_before)
  let windows = app.windows()
  assert(windows.len() == 2 and windows[0].id != windows[1].id)
  app.quit()

fn refresh_windows(app: gpui::App, main_drawn: Ref<Int>, child_drawn: Ref<Int>) -> Unit
  let main_before = main_drawn.get()
  let child_before = child_drawn.get()
  assert(main_before >= 2 and child_before >= 2)
  app.refresh_windows()
  let _ = app.spawn_task(|async_app| async_app.update(|cx| close_windows(cx, main_drawn, child_drawn, main_before, child_before)))

fn next_turn(app: gpui::App, main_drawn: Ref<Int>, child_drawn: Ref<Int>) -> Unit
  let _ = app.spawn_task(|async_app| async_app.update(|cx| refresh_windows(cx, main_drawn, child_drawn)))

fn mouse_button_index(button: gpui::MouseButton) -> Int
  match button
    Left => 0
    Right => 1
    Middle => 2
    OtherButton(code) => code

fn main() -> Unit
  assert(mouse_button_index(Left) == 0 and mouse_button_index(Right) == 1 and mouse_button_index(Middle) == 2)
  let main_drawn = Ref::new(0)
  let child_drawn = Ref::new(0)
  let action: dyn gpui::Action = Refresh {}
  let refreshed = Ref::new(false)
  let app = gpui::app(Panel { name: "Main", rendered: main_drawn })
    .on_typed_action(action, |_| refreshed.set(true))
  let key = gpui::global_key<Int>()
  let value = app.new(|cx| {
    assert(cx.try_global(key) == None and cx.window_handles().len() == 0)
    cx.set_global(key, 9)
    cx.as_app().activate(true)
    assert(cx.global(key) == 9)
    10
  })
  let typed = app.context.typed(value)
  let weak = typed.weak_entity()
  assert(weak.update(app.context, |n| n + 1) == Ok(()) and value.read() == 11)
  let job = typed.spawn_task(|weak, async_app| async_app.update(|cx| cx.global(key)))
  assert(job.result(2s) == Ok(9))
  value.release(app.context)
  assert(weak.update(app.context, |n| n + 1) == Err("entity was released"))
  let options = gpui::window_options("Main", 360, 240)
  assert(options.window.dispatch_action(action, app) and refreshed.get())
  let child = app.open_window(gpui::window_options("Inspector", 220, 160),
    |window, cx| {
      assert(window.window_handle().snapshot().map_or(false, |_| true))
      Panel { name: "Inspector", rendered: child_drawn }
    })
  let _ = match child.into_any().snapshot()
    Some(window) =>
      window.spawn_task(app, child.into_any(), |cx| {
        let start = cx.background_executor().now()
        assert(cx.background_executor().now() >= start)
      })
    None => panic("missing inspector window before starting the event loop")
  let _ = app.spawn_task(|async_app| async_app.update(|cx| next_turn(cx, main_drawn, child_drawn)))
  match app.run(options)
    Ok(_) => ()
    Err(reason) => panic(reason)
  assert(not child.into_any().snapshot().map_or(false, |_| true) and app.window_handles().len() == 0)
  print("PASS two native GPUI windows opened, refreshed and closed")
INSTAR
./instar pkg sync "$work"
./instar build "$work" -o "$work/windows"
"$work/windows"
