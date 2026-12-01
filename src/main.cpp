#include "Capture.hpp"
#include "Portal.hpp"

#include <hyprtoolkit/core/Backend.hpp>
#include <hyprtoolkit/core/Timer.hpp>
#include <hyprtoolkit/element/Button.hpp>
#include <hyprtoolkit/element/Checkbox.hpp>
#include <hyprtoolkit/element/ColumnLayout.hpp>
#include <hyprtoolkit/element/Image.hpp>
#include <hyprtoolkit/element/Null.hpp>
#include <hyprtoolkit/element/Rectangle.hpp>
#include <hyprtoolkit/element/RowLayout.hpp>
#include <hyprtoolkit/element/ScrollArea.hpp>
#include <hyprtoolkit/element/Text.hpp>
#include <hyprtoolkit/window/Window.hpp>
#include <xkbcommon/xkbcommon-keysyms.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <optional>
#include <string_view>
#include <sys/mman.h>
#include <tuple>
#include <unistd.h>

namespace {
using namespace Hyprtoolkit;
using namespace Hyprutils::Math;
using namespace Hyprutils::Memory;
using namespace picker;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

constexpr auto Absolute = CDynamicSize::HT_SIZE_ABSOLUTE;
constexpr auto Percent = CDynamicSize::HT_SIZE_PERCENT;
constexpr auto Auto = CDynamicSize::HT_SIZE_AUTO;
constexpr size_t Columns = 3;
constexpr size_t CardsBeforeScrolling = Columns * 2;
constexpr double RowHeight = 160;
constexpr size_t RowGap = 8;
constexpr double RowPitch = RowHeight + RowGap;
constexpr auto PreviewInterval = 33'333'333ns;
constexpr auto ScrollInterval = 8ms;
constexpr auto ScrollSmoothing = std::chrono::duration<double>(40ms);
constexpr std::array Tabs{Kind::Window, Kind::Screen, Kind::Workspace, Kind::Region};
constexpr std::array TabLabels{"Windows", "Monitors", "Workspaces", "Region"};
constexpr size_t MonitorTab = std::ranges::find(Tabs, Kind::Screen) - Tabs.begin();

CDynamicSize full() { return {Percent, Percent, {1, 1}}; }

auto workspaceOrder(const Source* source) {
    const std::string_view name = source->name;
    uint64_t number = 0;
    const auto [end, error] = std::from_chars(name.data(), name.data() + name.size(), number);
    const bool numbered = error == std::errc{} && end == name.data() + name.size();
    return std::tuple{!numbered, numbered ? number : 0, name};
}

class PreviewFile {
  public:
    ~PreviewFile() {
        if (fd >= 0)
            close(fd);
    }

    PreviewFile() = default;
    PreviewFile(const PreviewFile&) = delete;
    PreviewFile& operator=(const PreviewFile&) = delete;

    std::string update(const std::vector<uint8_t>& png) {
        if (fd < 0)
            fd = memfd_create("hyprsharepicker-thumbnail", MFD_CLOEXEC);
        if (fd < 0 || ftruncate(fd, png.size()) < 0)
            return {};
        for (size_t offset = 0; offset < png.size();) {
            const auto count = pwrite(fd, png.data() + offset, png.size() - offset, offset);
            if (count < 0 && errno == EINTR)
                continue;
            if (count <= 0)
                return {};
            offset += count;
        }

        // Hyprtoolkit 0.7 caches embedded images by their allocation address.
        // Give each update a distinct path to the same in-memory file instead.
        static uint64_t revision = 0;
        std::string path = "/proc/self/fd/";
        for (uint64_t version = ++revision; version; version >>= 1)
            path += version & 1 ? "./" : "/";
        return path + std::to_string(fd);
    }

  private:
    int fd = -1;
};

class Picker {
  public:
    Picker(CSharedPointer<IBackend> backend, bool remember) : backend(std::move(backend)), rememberByDefault(remember) {}

    bool open() {
        sources = launchedByPortal() ? portalSources() : capture.desktopSources();
        if (launchedByPortal() && !std::getenv("XDPH_OUTPUT_SHARING_LIST")) {
            // Older portal versions discover monitors in the picker itself.
            for (auto& source : capture.desktopSources())
                if (source.kind == Kind::Screen)
                    sources.push_back(std::move(source));
        }
        window = CWindowBuilder::begin()
            ->type(HT_WINDOW_TOPLEVEL)
            ->appTitle("Select what to share")
            ->appClass("hyprland-share-picker")
            ->preferredSize({780, 516})
            ->minSize({440, 400})
            ->resizable(true)
            ->commence();
        if (!window)
            return false;
        build();
        window->m_events.closeRequest.listenStatic([this] { finish(false); });
        window->m_events.keyboardKey.listenStatic([this](const Input::SKeyboardKeyEvent& event) { key(event); });
        window->m_events.mouseButton.listenStatic([this](Input::eMouseButton button, bool down) {
            if (button == Input::MOUSE_BUTTON_LEFT && down) {
                stopScrolling();
                selectAtCursor(window->cursorPos());
            }
        });
        if (const int fd = capture.fd(); fd >= 0)
            backend->addFd(fd, [this, fd] {
                if (!capture.dispatch())
                    backend->removeFd(fd);
            });
        schedulePreviews();
        window->open();
        return true;
    }

    std::string result;

  private:
    CSharedPointer<IBackend> backend;
    bool rememberByDefault;
    Capture capture;
    CSharedPointer<IWindow> window;
    CSharedPointer<CColumnLayoutElement> layout;
    CSharedPointer<CScrollAreaElement> scroll;
    CAtomicSharedPointer<CTimer> scrollTimer;
    Clock::time_point lastScrollTick;
    double scrollTarget = 0;
    double scrollOffset = 0;
    CSharedPointer<CCheckboxElement> remember;
    CSharedPointer<CButtonElement> share;
    std::array<CSharedPointer<CButtonElement>, Tabs.size()> tabs;
    std::vector<Source> sources;
    std::vector<const Source*> choices;
    std::vector<CSharedPointer<CRowLayoutElement>> rows;
    std::vector<CSharedPointer<CRectangleElement>> cards;
    std::vector<CBox> monitorBoxes;
    CSharedPointer<CNullElement> monitorCanvas;
    std::optional<size_t> selected;
    size_t tab = MonitorTab;
    bool choosingRegion = false;
    std::string region;

    void schedulePreviews() {
        backend->addTimer(PreviewInterval, [this](auto, void*) {
            capture.tick();
            schedulePreviews();
        }, nullptr);
    }

    CSharedPointer<CTextElement> text(std::string label, CFontSize size = {CFontSize::HT_FONT_TEXT}) {
        return CTextBuilder::begin()->text(std::move(label))->fontSize(std::move(size))
            ->color([this] { return backend->getPalette()->m_colors.text; })->commence();
    }

    void build() {
        auto background = CRectangleBuilder::begin()->size(full())
            ->color([this] { return backend->getPalette()->m_colors.background; })->commence();
        window->m_rootElement->addChild(background);
        layout = CColumnLayoutBuilder::begin()->size(full())->gap(12)->commence();
        layout->setMargin(16);
        background->addChild(layout);
        layout->addChild(text("Select what to share", {CFontSize::HT_FONT_H1}));

        auto tabRow = CRowLayoutBuilder::begin()->size({Percent, Absolute, {1, 34}})->commence();
        for (size_t i = 0; i < tabs.size(); ++i) {
            tabs[i] = CButtonBuilder::begin()->label(TabLabels[i])->size({Percent, Percent, {0.25, 1.0}})
                ->accent(i == tab)->onMainClick([this, i](auto) { changeTab(i); })->commence();
            tabRow->addChild(tabs[i]);
        }
        layout->addChild(tabRow);

        scroll = CScrollAreaBuilder::begin()->size({Percent, Absolute, {1, 1}})
            ->blockUserScroll(true)->showScrollbar(true)->commence();
        scroll->setGrow(true);
        scroll->setReceivesMouse(true);
        scroll->setMouseAxis([this](Input::eAxisAxis axis, float delta) {
            if (canScroll() && axis == Input::AXIS_AXIS_VERTICAL && delta != 0)
                scrollTo(pendingScroll() + delta);
        });
        layout->addChild(scroll);

        auto footer = CRowLayoutBuilder::begin()->size({Percent, Absolute, {1, 34}})->gap(8)->commence();
        remember = CCheckboxBuilder::begin()->toggled(rememberByDefault)->commence();
        auto rememberLabel = text("Remember this choice");
        rememberLabel->setReceivesMouse(true);
        rememberLabel->setMouseButton([this](auto button, bool down) {
            if (button == Input::MOUSE_BUTTON_LEFT && !down)
                remember->setState(!remember->state());
        });
        footer->addChild(remember);
        footer->addChild(rememberLabel);
        auto spacer = CNullBuilder::begin()->commence();
        spacer->setGrow(true);
        footer->addChild(spacer);
        footer->addChild(CButtonBuilder::begin()->label("Cancel")->onMainClick([this](auto) { finish(false); })->commence());
        share = CButtonBuilder::begin()->label("Share")->accent(true)->enabled(false)
            ->onMainClick([this](auto) { finish(true); })->commence();
        footer->addChild(share);
        layout->addChild(footer);
        changeTab(tab);
    }

    void changeTab(size_t index) {
        const size_t previous = tab;
        tab = index;
        selected.reset();
        choices.clear();
        for (const auto& source : sources)
            if (source.kind == Tabs[tab])
                choices.push_back(&source);
        if (Tabs[tab] == Kind::Workspace)
            std::ranges::stable_sort(choices, {}, workspaceOrder);
        if (previous != tab) {
            tabs[previous]->rebuild()->accent(false)->commence();
            tabs[tab]->rebuild()->accent(true)->commence();
        }
        buildChoices();
    }

    void center(const CSharedPointer<IElement>& element) {
        element->setPositionMode(IElement::HT_POSITION_ABSOLUTE);
        element->setPositionFlag(IElement::HT_POSITION_FLAG_CENTER, true);
    }

    std::vector<CBox> monitorLayout() const {
        std::vector<CBox> boxes;
        if (tab != MonitorTab || choices.size() < 2)
            return boxes;
        for (const auto* choice : choices) {
            const auto geometry = capture.monitorGeometry(choice->name);
            if (!geometry)
                return {};
            const CBox box{Vector2D{geometry->x, geometry->y}, Vector2D{geometry->width, geometry->height}};
            // Use the grid for overlapping outputs so every card remains clickable.
            if (std::ranges::any_of(boxes, [&](const CBox& other) { return !box.intersection(other).empty(); }))
                return {};
            boxes.push_back(box);
        }
        return boxes;
    }

    void buildMonitorLayout() {
        auto topLeft = monitorBoxes.front().pos();
        auto bottomRight = monitorBoxes.front().extent();
        for (const auto& box : monitorBoxes) {
            topLeft = {std::min(topLeft.x, box.x), std::min(topLeft.y, box.y)};
            bottomRight = bottomRight.getComponentMax(box.extent());
        }

        monitorCanvas = CNullBuilder::begin()->size(full())->commence();
        for (size_t index = 0; index < choices.size(); ++index) {
            auto card = makeCard(index, {Absolute, Absolute, {1, 1}});
            card->setPositionMode(IElement::HT_POSITION_ABSOLUTE);
            monitorCanvas->addChild(card);
        }
        monitorCanvas->setRepositioned([this, topLeft, extent = bottomRight - topLeft, previousSize = Vector2D{}]() mutable {
            const auto size = monitorCanvas->size();
            if (size == previousSize || size.x <= 0 || size.y <= 0)
                return;
            previousSize = size;
            const double scale = std::min(size.x / extent.x, size.y / extent.y);
            const auto offset = (size - extent * scale) / 2;
            for (size_t index = 0; index < cards.size(); ++index) {
                const auto& box = monitorBoxes[index];
                const auto cardSize = box.size() * scale;
                const double inset = std::min({4.0, cardSize.x / 4, cardSize.y / 4});
                const Vector2D padding{inset, inset};
                cards[index]->setAbsolutePosition(offset + (box.pos() - topLeft) * scale + padding);
                cards[index]->rebuild()->size({Absolute, Absolute, cardSize - padding * 2})->commence();
            }
        });
        scroll->addChild(monitorCanvas);
    }

    void buildChoices() {
        stopScrolling();
        capture.clear();
        scroll->clearChildren();
        monitorCanvas.reset();
        monitorBoxes = monitorLayout();
        scroll->setScroll({0, 0});
        scroll->rebuild()->scrollY(canScroll())->commence();
        scrollOffset = 0;
        rows.clear();
        cards.clear();
        updateShare();
        if (Tabs[tab] == Kind::Region) {
            auto panel = CColumnLayoutBuilder::begin()->size({Auto, Auto, {1, 1}})->gap(12)->commence();
            center(panel);
            panel->addChild(text(region.empty() ? "Drag over the part of the screen you want to share." : "Region selected"));
            panel->addChild(CButtonBuilder::begin()->label(region.empty() ? "Choose region…" : "Choose another region…")
                ->onMainClick([this](auto) { chooseRegion(); })->commence());
            scroll->addChild(panel);
            return;
        }
        if (choices.empty()) {
            constexpr std::array messages{"No shareable windows", "No shareable monitors", "No shareable workspaces"};
            auto label = text(messages[tab]);
            center(label);
            scroll->addChild(label);
            return;
        }

        if (!monitorBoxes.empty()) {
            buildMonitorLayout();
            return;
        }

        const bool scrollable = canScroll();
        const size_t columns = std::min(Columns, choices.size());
        const auto rowSize = scrollable ? CDynamicSize{Percent, Absolute, {1.0, RowHeight}}
                                       : CDynamicSize{Percent, Percent, {1.0, choices.size() > Columns ? 0.48 : 1.0}};
        auto grid = CColumnLayoutBuilder::begin()
            ->size(scrollable ? CDynamicSize{Percent, Auto, {1, 1}} : full())->gap(RowGap)->commence();
        if (scrollable)
            grid->setRepositioned([this] { scrollOffset = std::round(scroll->getCurrentScroll().y); });
        scroll->addChild(grid);
        for (size_t index = 0; index < choices.size();) {
            auto row = CRowLayoutBuilder::begin()->size(CDynamicSize{rowSize})->commence();
            const size_t rowEnd = std::min(choices.size(), index + columns);
            for (; index < rowEnd; ++index)
                row->addChild(makeCard(index, {Percent, Percent, {1.0 / columns, 1.0}}));
            grid->addChild(row);
            rows.push_back(row);
        }
    }

    colorFn border(size_t index) {
        return [this, index] {
            const auto& colors = backend->getPalette()->m_colors;
            return selected == index ? colors.accent : colors.alternateBase;
        };
    }

    CSharedPointer<IElement> makeCard(size_t index, CDynamicSize size) {
        const auto& source = *choices[index];
        const int rounding = backend->getPalette()->m_vars.bigRounding;
        auto card = CRectangleBuilder::begin()->size(std::move(size))
            ->rounding(rounding)->borderThickness(2)->borderColor(border(index))
            ->color([this] { return backend->getPalette()->m_colors.base; })->commence();
        card->animateBorderColor(SNoAnimation{});
        if (monitorBoxes.empty())
            card->setMargin(canScroll() ? 6 : 4);
        cards.push_back(card);

        auto layout = CColumnLayoutBuilder::begin()->size(full())->gap(3)->commence();
        layout->setMargin(6);
        card->addChild(layout);

        auto preview = CRectangleBuilder::begin()->size({Percent, Absolute, {1, 1}})
            ->rounding(backend->getPalette()->m_vars.smallRounding)
            ->color([this] { return backend->getPalette()->m_colors.background; })->commence();
        preview->setGrow(true);
        layout->addChild(preview);
        auto status = text("Loading preview…", {CFontSize::HT_FONT_SMALL});
        center(status);
        preview->addChild(status);

        auto image = CImageBuilder::begin()->size(full())->fitMode(IMAGE_FIT_MODE_CONTAIN)
            ->rounding(backend->getPalette()->m_vars.smallRounding)->sync(true)->commence();
        auto updateImage = [preview, status, image, file = std::make_shared<PreviewFile>(), showing = false](const std::vector<uint8_t>& png) mutable {
            auto path = png.empty() ? std::string{} : file->update(png);
            if (path.empty()) {
                if (showing) {
                    preview->removeChild(image);
                    preview->addChild(status);
                }
                status->setText("Preview unavailable");
                showing = false;
                return;
            }
            image->rebuild()->path(std::move(path))->commence();
            if (!showing) {
                preview->removeChild(status);
                preview->addChild(image);
                showing = true;
            }
        };
        capture.watch(source, std::move(updateImage), [this, rowTop = (index / Columns) * RowPitch] {
            if (!canScroll())
                return true;
            const double top = scroll->getCurrentScroll().y;
            const double height = scroll->size().y;
            return height > 0 && rowTop < top + height && rowTop + RowHeight > top;
        });

        auto label = CButtonBuilder::begin()->label(std::string(source.name))->ellipsize(true)
            ->noBg(true)->noBorder(true)->size({Percent, Absolute, {1, 27}})->commence();
        label->setTooltip(source.detail.empty() ? std::string(source.name) : source.name + "\n" + source.detail);
        layout->addChild(label);
        return card;
    }

    void updateShare() {
        const auto enabled = Tabs[tab] == Kind::Region ? !region.empty() : selected.has_value();
        share->rebuild()->enabled(enabled)->accent(enabled)->commence();
    }

    void select(size_t index) {
        const auto previous = selected;
        if (previous == index)
            return;
        selected = index;
        if (previous)
            cards[*previous]->rebuild()->borderColor(border(*previous))->commence();
        cards[index]->rebuild()->borderColor(border(index))->commence();
        if (!previous)
            updateShare();
    }

    void selectAtCursor(const Vector2D& cursor) {
        // Hyprtoolkit retains the hovered child until the pointer moves again.
        auto point = cursor - layout->posFromParent() - scroll->posFromParent();
        if (!CBox{Vector2D{}, scroll->size()}.containsPoint(point))
            return;
        if (monitorCanvas) {
            point -= monitorCanvas->posFromParent();
            for (size_t index = 0; index < cards.size(); ++index) {
                const auto& card = cards[index];
                if (CBox{card->posFromParent(), card->size()}.containsPoint(point)) {
                    select(index);
                    return;
                }
            }
            return;
        }
        point.y += scrollOffset;
        const size_t columns = std::min(Columns, choices.size());
        for (size_t row = 0; row < rows.size(); ++row) {
            const auto local = point - rows[row]->posFromParent();
            if (!CBox{Vector2D{}, rows[row]->size()}.containsPoint(local))
                continue;
            const size_t end = std::min(cards.size(), (row + 1) * columns);
            for (size_t index = row * columns; index < end; ++index) {
                const auto& card = cards[index];
                if (CBox{card->posFromParent(), card->size()}.containsPoint(local)) {
                    select(index);
                    return;
                }
            }
            return;
        }
    }

    bool canScroll() const { return monitorBoxes.empty() && choices.size() > CardsBeforeScrolling; }

    double pendingScroll() {
        return scrollTimer ? scrollTarget : scroll->getCurrentScroll().y;
    }

    double clampScroll(double top) {
        const size_t rows = (choices.size() + Columns - 1) / Columns;
        const double height = rows * RowPitch - RowGap;
        return std::clamp(top, 0.0, std::max(0.0, height - scroll->size().y));
    }

    void scrollTo(double top) {
        scrollTarget = clampScroll(top);
        if (!scrollTimer && scrollTarget != scroll->getCurrentScroll().y) {
            lastScrollTick = Clock::now();
            scheduleScroll();
        }
    }

    void scheduleScroll() {
        scrollTimer = backend->addTimer(ScrollInterval, [this](auto, void*) {
            const auto now = Clock::now();
            const double top = scroll->getCurrentScroll().y;
            scrollTarget = clampScroll(scrollTarget);
            const double fraction = 1.0 - std::exp(-(now - lastScrollTick) / ScrollSmoothing);
            const bool settled = std::abs(scrollTarget - top) < 0.5;
            const double next = settled ? scrollTarget : std::lerp(top, scrollTarget, fraction);
            lastScrollTick = now;
            scroll->setScroll({0.0, next});
            if (settled || scroll->getCurrentScroll().y == top)
                scrollTimer.reset();
            else
                scheduleScroll();
        }, nullptr);
    }

    void stopScrolling() {
        if (scrollTimer) {
            scrollTimer->cancel();
            scrollTimer.reset();
        }
    }

    void showSelected(size_t index) {
        if (!canScroll())
            return;
        const double rowTop = (index / Columns) * RowPitch;
        const double top = pendingScroll();
        const double minScroll = std::min(rowTop, rowTop + RowHeight - scroll->size().y);
        scrollTo(std::clamp(top, minScroll, rowTop));
    }

    void chooseRegion() {
        if (choosingRegion)
            return;
        choosingRegion = true;
        window->close();
        backend->addTimer(100ms, [this](auto, void*) {
            auto selection = selectRegion();
            if (!selection.empty())
                region = std::move(selection);
            choosingRegion = false;
            buildChoices();
            window->open();
        }, nullptr);
    }

    void selectMonitor(int horizontal, int vertical) {
        if (!selected) {
            const auto first = std::ranges::min_element(monitorBoxes, {}, [](const CBox& box) {
                return std::pair{box.y, box.x};
            });
            select(first - monitorBoxes.begin());
            return;
        }

        const auto& current = monitorBoxes[*selected];
        const auto origin = current.middle();
        auto nearest = *selected;
        double bestDistance = std::numeric_limits<double>::infinity();
        for (size_t index = 0; index < monitorBoxes.size(); ++index) {
            const auto& box = monitorBoxes[index];
            const auto center = box.middle();
            const auto delta = center - origin;
            const double forward = horizontal * delta.x + vertical * delta.y;
            const double halfSpan = horizontal ? (current.w + box.w) / 2 : (current.h + box.h) / 2;
            if (forward < halfSpan)
                continue;
            const double distance = origin.distanceSq(center);
            if (distance < bestDistance) {
                nearest = index;
                bestDistance = distance;
            }
        }
        select(nearest);
    }

    void key(const Input::SKeyboardKeyEvent& event) {
        if (!event.down)
            return;
        switch (event.xkbKeysym) {
            case XKB_KEY_Escape: finish(false); return;
            case XKB_KEY_Tab:
            case XKB_KEY_ISO_Left_Tab:
                changeTab((tab + (event.modMask & Input::HT_MODIFIER_SHIFT ? Tabs.size() - 1 : 1)) % Tabs.size());
                return;
            case XKB_KEY_Return:
            case XKB_KEY_KP_Enter:
                if (Tabs[tab] == Kind::Region && region.empty())
                    chooseRegion();
                else
                    finish(true);
                return;
        }
        if (choices.empty())
            return;
        int horizontal = 0;
        int vertical = 0;
        switch (event.xkbKeysym) {
            case XKB_KEY_Left: horizontal = -1; break;
            case XKB_KEY_Right: horizontal = 1; break;
            case XKB_KEY_Up: vertical = -1; break;
            case XKB_KEY_Down: vertical = 1; break;
            default: return;
        }
        if (monitorCanvas) {
            selectMonitor(horizontal, vertical);
            return;
        }
        const double scrollTop = scroll->getCurrentScroll().y;
        const size_t firstVisible = static_cast<size_t>(std::max(0.0, scrollTop + RowGap) / RowPitch) * Columns;
        const auto current = static_cast<int>(selected.value_or(firstVisible));
        const int index = current + horizontal + vertical * static_cast<int>(Columns);
        const size_t next = std::clamp(selected ? index : current, 0, static_cast<int>(choices.size() - 1));
        select(next);
        showSelected(next);
    }

    void finish(bool submit) {
        if (submit) {
            const auto selection = Tabs[tab] == Kind::Region ? region : selected ? choices[*selected]->selection : std::string{};
            if (selection.empty())
                return;
            result = std::string("[SELECTION]") + (remember->state() ? "r/" : "/") + selection;
        }
        stopScrolling();
        capture.clear();
        window->close();
        backend->destroy();
    }
};
}

int main(int argc, char** argv) {
    bool remember = false;
    for (int i = 1; i < argc; ++i) {
        const std::string_view option{argv[i]};
        if (option == "--help") {
            std::cout << "Usage: hyprsharepicker [--allow-token]\n";
            return 0;
        }
        if (option != "--allow-token") {
            std::cerr << "hyprsharepicker: unknown option: " << option << '\n';
            return 2;
        }
        remember = true;
    }

    Hyprutils::CLI::CLogger logger;
    logger.setEnableStdout(false);
    Hyprtoolkit::IBackend::SBackendCreationData backendData;
    backendData.pLogConnection = Hyprutils::Memory::makeShared<Hyprutils::CLI::CLoggerConnection>(logger);
    auto backend = Hyprtoolkit::IBackend::createWithData(backendData);
    if (!backend) {
        std::cerr << "[XDPH_PICKER_ERROR] Could not initialize Hyprtoolkit\n";
        return 1;
    }
    backend->setLogFn([](auto, const auto& message) { std::cerr << message << '\n'; });
    Picker picker(backend, remember);
    if (!picker.open()) {
        std::cerr << "[XDPH_PICKER_ERROR] Could not open the picker window\n";
        backend->destroy();
        return 1;
    }
    backend->enterLoop();
    if (!picker.result.empty())
        std::cout << picker.result << '\n';
}
