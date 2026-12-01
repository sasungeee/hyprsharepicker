#pragma once

#include "Portal.hpp"

#include <functional>
#include <memory>
#include <optional>
#include <string_view>

namespace picker {
struct MonitorGeometry {
    int32_t x;
    int32_t y;
    int32_t width;
    int32_t height;
};

class Capture {
  public:
    using ImageCallback = std::function<void(const std::vector<uint8_t>&)>;

    Capture();
    ~Capture();
    int fd() const;
    bool dispatch();
    void tick();
    void clear();
    void watch(const Source&, ImageCallback, std::function<bool()> visible);
    std::vector<Source> desktopSources() const;
    std::optional<MonitorGeometry> monitorGeometry(std::string_view name) const;

  private:
    struct Connection;
    std::unique_ptr<Connection> connection;
};
}
