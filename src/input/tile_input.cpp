#include "input/tile_input.h"

#include "input/cursor.h"
#include "input/cursor_internal.h"
#include "input/seat.h"
#include "output/output.h"
#include "scene/ssd_frame.h"
#include "server/focus.h"
#include "server/ipc.h"
#include "server/server.h"
#include "view/view.h"
#include "wlr.h"

#include <algorithm>
#include <cmath>
#include <linux/input-event-codes.h>
#include <nlohmann/json.hpp>
#include <ranges>
#include <span>
#include <utility>

namespace umbriel {

  namespace {
    constexpr double kTileDragThreshold = 6.0;
    constexpr int kMotionIntervalMs = 4;
    constexpr uint32_t kGestureKeys = WLR_MODIFIER_CTRL | WLR_MODIFIER_ALT;

    bool keyHeld(const Server& server, uint32_t keycode) {
      const wlr_keyboard* keyboard = wlr_seat_get_keyboard(server.seat()->wlr());
      return keyboard != nullptr
          && std::ranges::contains(std::span(keyboard->keycodes, keyboard->num_keycodes), keycode);
    }
  } // namespace

  TileInput::TileInput(Server& server)
      : m_server(server), m_motionPacer(wl_display_get_event_loop(server.display()), kMotionIntervalMs, [this] {
          if (m_grab && m_grab->dragging && !m_grab->cancelled) {
            sendGrab("move");
          }
        }) {}

  bool TileInput::listening() const { return m_server.ipc() != nullptr && m_server.ipc()->tileInputWanted(); }

  bool TileInput::manages(const View* view) const {
    return view != nullptr
        && view->extForeignIdentifier() != nullptr
        && m_windows.contains(view->extForeignIdentifier())
        && listening();
  }

  bool TileInput::lift(View& view, int width, int height) {
    if (!m_grab || !m_grab->dragging || m_grab->cancelled || !manages(&view)) {
      return false;
    }
    if (m_grab->part == "zone") {
      // The zone stood for this window, so that the rest of the drag belongs to it.
      m_grab->part = "window";
      m_grab->name = view.extForeignIdentifier();
      m_grab->cursor = "grabbing";
      m_server.cursor()->refreshInteractiveCursor();
    }
    if (view.extForeignIdentifier() != m_grab->name) {
      return false;
    }
    const int bar = view.titleBarHeight();
    const wlr_box shown = view.presentedBox();
    m_grab->gripX = std::clamp((m_grab->startX - shown.x) / std::max(1, shown.width), 0.0, 1.0);
    m_grab->gripY = std::clamp((m_grab->startY - shown.y + bar) / std::max(1, shown.height + bar), 0.0, 1.0);
    m_grab->lifted = true;
    view.raiseToTop();
    // The card is a smaller picture of the window, whose client draws nothing new for it.
    const View::ClientSize client = view.scheduledSize();
    const wlr_box natural{
        .width = view.toTileLength(client.width > 0 ? client.width : shown.width),
        .height = view.toTileLength(client.height > 0 ? client.height : shown.height) + bar,
    };
    const double shrinkage =
        std::min({1.0, static_cast<double>(width) / natural.width, static_cast<double>(height) / natural.height});
    const wlr_box card{
        shown.x, shown.y - bar, static_cast<int>(std::lround(natural.width * shrinkage)),
        static_cast<int>(std::lround(natural.height * shrinkage)) + bar
    };
    static_cast<void>(view.setFloatingFrame(card, true, &natural));
    followPointer(view);
    return true;
  }

  void TileInput::followPointer(View& view) const {
    if (!m_grab || !m_grab->lifted || m_grab->cancelled || view.extForeignIdentifier() != m_grab->name) {
      return;
    }
    const wlr_cursor* cursor = m_server.cursor()->wlr();
    const int bar = view.titleBarHeight();
    const wlr_box shown = view.presentedBox();
    view.snapPosition(
        static_cast<int>(std::lround(cursor->x - (m_grab->gripX * shown.width))),
        static_cast<int>(std::lround(cursor->y - (m_grab->gripY * (shown.height + bar)) + bar))
    );
    view.syncOwnedPresentation();
  }

  bool TileInput::overTiles() const {
    const wlr_cursor* cursor = m_server.cursor()->wlr();
    const Output* output =
        m_server.outputFromWlr(wlr_output_layout_output_at(m_server.outputLayout(), cursor->x, cursor->y));
    return output != nullptr && std::ranges::any_of(m_server.views(), [&](const auto& view) {
             return view->mapped()
                 && view->onActiveWorkspace()
                 && view->currentOutput() == output
                 && manages(view.get());
           });
  }

  bool TileInput::gestureKeysHeld() const {
    return (m_server.keyboardModifiers() & (kGestureKeys | WLR_MODIFIER_LOGO)) == kGestureKeys;
  }

  const TileInput::Zone* TileInput::zoneAt(const View* view, const LayerSurface* layer) const {
    if (m_zones.empty()
        || !listening()
        || (layer != nullptr && cursor_detail::overviewPassthroughLayer(layer))
        || (view != nullptr && !manages(view))) {
      return nullptr;
    }
    const wlr_cursor* cursor = m_server.cursor()->wlr();
    const auto zone = std::ranges::find_if(m_zones, [cursor](const Zone& candidate) {
      return wlr_box_contains_point(&candidate.box, cursor->x, cursor->y);
    });
    return zone != m_zones.end() ? &*zone : nullptr;
  }

  bool TileInput::completesDoubleClick(uint32_t timeMsec, const std::string& name) {
    const wlr_cursor* cursor = m_server.cursor()->wlr();
    const double dx = cursor->x - m_lastClick.x;
    const double dy = cursor->y - m_lastClick.y;
    const bool completes = m_lastClick.name == name
        && timeMsec - m_lastClick.timeMsec <= cursor_detail::kDoubleClickMsec
        && dx * dx + dy * dy <= cursor_detail::kDoubleClickSlop * cursor_detail::kDoubleClickSlop;
    m_lastClick = completes ? Click{} : Click{timeMsec, cursor->x, cursor->y, name};
    return completes;
  }

  void TileInput::start(Grab grab) {
    m_grab = std::move(grab);
    m_server.cursor()->clearPointerFocus();
    m_server.cursor()->refreshInteractiveCursor();
    sendGrab("press");
  }

  bool TileInput::press(uint32_t timeMsec, uint32_t button, View* view, const LayerSurface* layer) {
    if (m_grab) {
      return true;
    }
    if (!listening() || (button != BTN_LEFT && button != BTN_RIGHT)) {
      return false;
    }
    const wlr_cursor* cursor = m_server.cursor()->wlr();
    const auto frame = m_server.focus().ssdFrameAt(cursor->x, cursor->y);
    View* under = frame ? frame->view : view;
    Grab grab{.button = button, .startX = cursor->x, .startY = cursor->y};

    const bool overPanel = layer != nullptr && cursor_detail::overviewPassthroughLayer(layer);
    if (button == BTN_LEFT && gestureKeysHeld() && !overPanel && overTiles()) {
      const bool selecting = (m_server.keyboardModifiers() & WLR_MODIFIER_SHIFT) != 0;
      grab.part = selecting ? "select" : keyHeld(m_server, KEY_V) ? "scale" : "pan";
      grab.cursor = selecting ? "crosshair" : grab.part == "scale" ? "zoom-in" : "grabbing";
      start(std::move(grab));
      return true;
    }
    if (const Zone* zone = zoneAt(under, layer); zone != nullptr && button == BTN_LEFT) {
      if (completesDoubleClick(timeMsec, zone->name)) {
        send("double", {{"part", "zone"}, {"name", zone->name}});
      }
      grab.part = "zone";
      grab.name = zone->name;
      grab.cursor = zone->cursor;
      start(std::move(grab));
      return true;
    }
    if (!manages(under)) {
      return false;
    }
    grab.name = under->extForeignIdentifier();
    if ((m_server.keyboardModifiers() & m_server.modKey()) != 0) {
      m_server.focus().focusView(under, FocusReason::Grab);
      grab.part = button == BTN_LEFT ? "window" : "resize";
      grab.cursor = button == BTN_LEFT ? "grabbing" : "all-scroll";
      start(std::move(grab));
      return true;
    }
    if (button != BTN_LEFT || !frame) {
      return false;
    }
    if (frame->part == SsdFramePart::TitleBar) {
      m_server.focus().focusView(under, FocusReason::PointerPress);
      if (completesDoubleClick(timeMsec, grab.name)) {
        send("double", {{"part", "window"}, {"name", grab.name}});
      }
      grab.part = "window";
      grab.cursor = "grabbing";
      start(std::move(grab));
      return true;
    }
    return frame->part == SsdFramePart::Resize;
  }

  bool TileInput::beginClientMove(View* view, uint32_t button, double x, double y) {
    if (!manages(view)) {
      return false;
    }
    if (!m_grab) {
      start({
          .button = button,
          .part = "window",
          .name = view->extForeignIdentifier(),
          .cursor = "grabbing",
          .startX = x,
          .startY = y,
      });
      motion();
    }
    return true;
  }

  bool TileInput::motion() {
    if (!m_grab) {
      return false;
    }
    if (m_grab->cancelled) {
      return true;
    }
    const wlr_cursor* cursor = m_server.cursor()->wlr();
    if (!m_grab->dragging) {
      const double dx = cursor->x - m_grab->startX;
      const double dy = cursor->y - m_grab->startY;
      if (dx * dx + dy * dy < kTileDragThreshold * kTileDragThreshold) {
        return true;
      }
      m_grab->dragging = true;
      m_lastClick = {};
      m_server.cursor()->refreshInteractiveCursor();
      sendGrab("drag");
      return true;
    }
    if (m_grab->lifted) {
      for (const auto& view : m_server.views()) {
        if (view->mapped() && view->extForeignIdentifier() != nullptr) {
          followPointer(*view);
        }
      }
    }
    m_motionPacer.schedule();
    return true;
  }

  bool TileInput::release(uint32_t button) {
    if (!m_grab || m_grab->button != button) {
      return false;
    }
    if (!m_grab->cancelled) {
      sendGrab(m_grab->dragging ? "drop" : "click");
    }
    m_grab.reset();
    m_server.cursor()->refreshPointerFocus();
    m_server.cursor()->refreshInteractiveCursor();
    return true;
  }

  bool TileInput::cancel() {
    if (!m_grab || m_grab->cancelled) {
      return false;
    }
    sendGrab("cancel");
    m_grab->cancelled = true;
    m_server.cursor()->refreshInteractiveCursor();
    return true;
  }

  bool TileInput::scroll(double notches, bool vertical, bool finger) {
    if (!gestureKeysHeld() || !listening() || !overTiles()) {
      return false;
    }
    send("scroll", {{"notches", notches}, {"vertical", vertical}, {"finger", finger}});
    return true;
  }

  bool TileInput::pinchBegin(uint32_t fingers) {
    if (!listening() || (fingers < 3 && !gestureKeysHeld()) || !overTiles()) {
      return false;
    }
    m_pinching = true;
    send("pinch-begin", nlohmann::json::object());
    return true;
  }

  bool TileInput::pinchUpdate(double scale) {
    if (m_pinching) {
      send("pinch", {{"scale", scale}});
    }
    return m_pinching;
  }

  bool TileInput::pinchEnd(bool cancelled) {
    if (m_pinching) {
      send("pinch-end", {{"cancelled", cancelled}});
    }
    return std::exchange(m_pinching, false);
  }

  bool TileInput::maximize(const View* view) {
    if (!manages(view)) {
      return false;
    }
    send("maximize", {{"part", "window"}, {"name", view->extForeignIdentifier()}});
    return true;
  }

  const char* TileInput::cursorName(const View* view, const LayerSurface* layer) const {
    if (m_grab) {
      const bool shown = !m_grab->cancelled && (m_grab->dragging || m_grab->part != "window");
      return shown ? m_grab->cursor.c_str() : "default";
    }
    if (gestureKeysHeld() && listening() && overTiles()) {
      return "grab";
    }
    const Zone* zone = zoneAt(view, layer);
    return zone != nullptr ? zone->cursor.c_str() : nullptr;
  }

  void TileInput::modifiersChanged() {
    if (m_grab && m_grab->dragging && !m_grab->cancelled) {
      sendGrab("move");
    }
  }

  void TileInput::sendGrab(std::string_view kind) {
    const uint32_t modifiers = m_server.keyboardModifiers();
    send(
        kind,
        {
            {"shift", (modifiers & WLR_MODIFIER_SHIFT) != 0},
            {"ctrl", (modifiers & WLR_MODIFIER_CTRL) != 0},
            {"alt", (modifiers & WLR_MODIFIER_ALT) != 0},
            {"part", m_grab->part},
            {"name", m_grab->name},
            {"start_x", m_grab->startX},
            {"start_y", m_grab->startY},
        }
    );
  }

  void TileInput::send(std::string_view kind, nlohmann::json details) {
    const wlr_cursor* cursor = m_server.cursor()->wlr();
    details["event"] = "tile_input";
    // Keeps repeated events apart, which the broadcast would drop as duplicates.
    details["sequence"] = ++m_sequence;
    details["kind"] = kind;
    details["x"] = cursor->x;
    details["y"] = cursor->y;
    m_server.ipc()->notifyTileInput(details);
  }

} // namespace umbriel
