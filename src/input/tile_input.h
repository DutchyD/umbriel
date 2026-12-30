#pragma once

#include "server/event_pacer.h"

#include <cstdint>
#include <nlohmann/json_fwd.hpp>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

extern "C" {
#include <wlr/util/box.h>
}

namespace umbriel {

  class LayerSurface;
  class Server;
  class View;

  // Hands the pointer input that belongs to an external tiler to it as tile_input events: drags of the windows it
  // manages, of the zones it registers, and of the canvas while Ctrl+Alt is held. Inert without a subscriber.
  class TileInput {
  public:
    struct Zone {
      std::string name;
      std::string cursor;
      wlr_box box{};
    };

    explicit TileInput(Server& server);

    void setWindows(std::unordered_set<std::string> ids) { m_windows = std::move(ids); }
    void setZones(std::vector<Zone> zones) { m_zones = std::move(zones); }
    bool manages(const View* view) const;
    // Shrinks the dragged window to a card of at most this size that follows the pointer until the drag ends. A dragged
    // zone becomes a drag of the window.
    bool lift(View& view, int width, int height);
    // Keeps the card at the pointer while its size changes.
    void followPointer(View& view) const;

    // What a press at the pointer starts; true when the press belongs to the tiler. `view` and `layer` are the hit.
    bool press(uint32_t timeMsec, uint32_t button, View* view, const LayerSurface* layer);
    // A client asked to move its own window, for a press at `x`, `y`.
    bool beginClientMove(View* view, uint32_t button, double x, double y);
    bool release(uint32_t button);
    bool grabbing() const { return m_grab.has_value(); }
    // True while a grab owns the pointer.
    bool motion();
    // Lets a running drag take on what the held modifier keys stand for.
    void modifiersChanged();
    bool cancel();
    bool scroll(double notches, bool vertical, bool finger);
    bool pinchBegin(uint32_t fingers);
    bool pinchUpdate(double scale);
    bool pinchEnd(bool cancelled);
    // The maximize button of a managed window.
    bool maximize(const View* view);
    // Whether cursorName depends on what the pointer is over.
    bool wantsHover() const { return !m_grab && !m_zones.empty(); }
    // Null when the tiler has no say in the cursor at the pointer.
    const char* cursorName(const View* view, const LayerSurface* layer) const;

  private:
    struct Grab {
      uint32_t button = 0;
      std::string part;
      std::string name;
      std::string cursor;
      double startX = 0;
      double startY = 0;
      bool dragging = false;
      bool cancelled = false;
      bool lifted = false;
      // Where the pointer holds the window, as a part of its frame.
      double gripX = 0;
      double gripY = 0;
    };
    struct Click {
      uint32_t timeMsec = 0;
      double x = 0;
      double y = 0;
      std::string name;
    };

    bool listening() const;
    // Whether the workspace on show under the pointer holds a managed window.
    bool overTiles() const;
    bool gestureKeysHeld() const;
    const Zone* zoneAt(const View* view, const LayerSurface* layer) const;
    void start(Grab grab);
    bool completesDoubleClick(uint32_t timeMsec, const std::string& name);
    void send(std::string_view kind, nlohmann::json details);
    void sendGrab(std::string_view kind);

    Server& m_server;
    std::unordered_set<std::string> m_windows;
    std::vector<Zone> m_zones;
    std::optional<Grab> m_grab;
    Click m_lastClick;
    bool m_pinching = false;
    uint64_t m_sequence = 0;
    EventPacer m_motionPacer;
  };

} // namespace umbriel
