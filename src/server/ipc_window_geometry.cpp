#include "input/cursor.h"
#include "server/ipc_commands.h"
#include "server/server.h"
#include "view/view.h"
#include "wlr.h"

#include <charconv>
#include <cmath>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace umbriel {

  namespace {
    constexpr const char* kUsage =
        "usage: window-set-geometry [--now] [--scaled] (<window-id> <x> <y> <width> <height> "
        "[<natural-width> <natural-height>])...";

    struct GeometryRequest {
      View* view = nullptr;
      wlr_box frame{};
      // The size that the window would have without being scaled.
      wlr_box natural{};
    };

    std::optional<int> parseCoordinate(const std::string& word) {
      int value = 0;
      const char* end = word.data() + word.size();
      const auto [stopped, error] = std::from_chars(word.data(), end, value);
      constexpr int kLimit = 1'000'000;
      if (error != std::errc{} || stopped != end || value < -kLimit || value > kLimit) {
        return std::nullopt;
      }
      return value;
    }

    View* mappedView(Server& server, const std::string& id) {
      for (const auto& view : server.views()) {
        const char* identifier = view->extForeignIdentifier();
        if (view->mapped() && identifier != nullptr && id == identifier) {
          return view.get();
        }
      }
      return nullptr;
    }
  } // namespace

  nlohmann::json IpcCommands::windowSetGeometry(Server& server, IpcArgs args) {
    const auto takeFlag = [&args](std::string_view flag) {
      const bool given = !args.empty() && args.front() == flag;
      args = args.subspan(given ? 1 : 0);
      return given;
    };
    const bool animate = !takeFlag("--now");
    const bool scaled = takeFlag("--scaled");
    const size_t wordsPerWindow = scaled ? 7 : 5;
    if (args.empty() || args.size() % wordsPerWindow != 0) {
      return nlohmann::json{{"err", kUsage}};
    }
    std::vector<GeometryRequest> requests;
    requests.reserve(args.size() / wordsPerWindow);
    for (size_t start = 0; start < args.size(); start += wordsPerWindow) {
      const auto x = parseCoordinate(args[start + 1]);
      const auto y = parseCoordinate(args[start + 2]);
      const auto width = parseCoordinate(args[start + 3]);
      const auto height = parseCoordinate(args[start + 4]);
      const auto naturalWidth = scaled ? parseCoordinate(args[start + 5]) : width;
      const auto naturalHeight = scaled ? parseCoordinate(args[start + 6]) : height;
      if (!x || !y || !width || !height || !naturalWidth || !naturalHeight || *width <= 0 || *height <= 0) {
        return nlohmann::json{{"err", kUsage}};
      }
      requests.push_back({
          .view = mappedView(server, args[start]),
          .frame = {.x = *x, .y = *y, .width = *width, .height = *height},
          .natural = {.width = *naturalWidth, .height = *naturalHeight},
      });
    }
    nlohmann::json frames = nlohmann::json::array();
    for (const auto& [view, frame, natural] : requests) {
      const auto placed = view != nullptr ? view->setFloatingFrame(frame, animate, &natural) : std::nullopt;
      if (!placed) {
        frames.push_back(nullptr);
        continue;
      }
      frames.push_back({
          {"x", placed->x},
          {"y", placed->y},
          {"width", placed->width},
          {"height", placed->height},
          {"title_bar", view->titleBarHeight()},
      });
    }
    return nlohmann::json{{"ok", frames}};
  }

  nlohmann::json IpcCommands::tileLift(Server& server, IpcArgs args) {
    const auto width = args.size() == 3 ? parseCoordinate(args[1]) : std::nullopt;
    const auto height = args.size() == 3 ? parseCoordinate(args[2]) : std::nullopt;
    if (!width || !height || *width <= 0 || *height <= 0) {
      return nlohmann::json{{"err", "usage: tile-lift <window-id> <width> <height>"}};
    }
    View* view = mappedView(server, args[0]);
    return nlohmann::json{{"ok", view != nullptr && server.cursor()->tileInput().lift(*view, *width, *height)}};
  }

  nlohmann::json IpcCommands::tileWindows(Server& server, IpcArgs args) {
    server.cursor()->tileInput().setWindows({args.begin(), args.end()});
    return nlohmann::json{{"ok", args.size()}};
  }

  nlohmann::json IpcCommands::tileZones(Server& server, IpcArgs args) {
    constexpr size_t kWordsPerZone = 6;
    if (args.size() % kWordsPerZone != 0) {
      return nlohmann::json{{"err", "usage: tile-zones (<name> <cursor> <x> <y> <width> <height>)..."}};
    }
    std::vector<TileInput::Zone> zones;
    zones.reserve(args.size() / kWordsPerZone);
    for (size_t start = 0; start < args.size(); start += kWordsPerZone) {
      const auto x = parseCoordinate(args[start + 2]);
      const auto y = parseCoordinate(args[start + 3]);
      const auto width = parseCoordinate(args[start + 4]);
      const auto height = parseCoordinate(args[start + 5]);
      if (!x || !y || !width || !height) {
        return nlohmann::json{{"err", "malformed zone " + args[start]}};
      }
      zones.push_back({.name = args[start], .cursor = args[start + 1], .box = {*x, *y, *width, *height}});
    }
    server.cursor()->tileInput().setZones(std::move(zones));
    return nlohmann::json{{"ok", args.size() / kWordsPerZone}};
  }

  nlohmann::json IpcCommands::windowRaise(Server& server, IpcArgs args) {
    std::vector<View*> views;
    views.reserve(args.size());
    for (const std::string& id : args) {
      if (View* view = mappedView(server, id); view != nullptr) {
        views.push_back(view);
      }
    }
    View::raiseInOrder(views);
    return nlohmann::json{{"ok", views.size()}};
  }

  nlohmann::json IpcCommands::pointerPosition(Server& server, IpcArgs /*args*/) {
    const wlr_cursor* cursor = server.cursor()->wlr();
    return nlohmann::json{{"ok", {{"x", cursor->x}, {"y", cursor->y}}}};
  }

  nlohmann::json IpcCommands::windowGrab(Server& server, IpcArgs /*args*/) {
    const Cursor* cursor = server.cursor();
    const View* view = cursor->grabbedView();
    const bool moving = cursor->isDraggingView(view);
    if (view == nullptr || view->extForeignIdentifier() == nullptr || (!moving && !cursor->isResizingView(view))) {
      return nlohmann::json{{"ok", nullptr}};
    }
    return nlohmann::json{
        {"ok",
         {{"id", view->extForeignIdentifier()},
          {"kind", moving ? "move" : "resize"},
          {"x", static_cast<int>(std::lround(cursor->wlr()->x))},
          {"y", static_cast<int>(std::lround(cursor->wlr()->y))}}}
    };
  }

} // namespace umbriel
