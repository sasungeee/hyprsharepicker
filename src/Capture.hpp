#pragma once

#include "Portal.hpp"

#include <functional>
#include <memory>

namespace picker {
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

  private:
    struct Connection;
    std::unique_ptr<Connection> connection;
};
}
