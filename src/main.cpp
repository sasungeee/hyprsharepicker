#include "Capture.hpp"
#include "Portal.hpp"

#include <hyprtoolkit/core/Backend.hpp>
#include <hyprtoolkit/element/Button.hpp>
#include <hyprtoolkit/element/Checkbox.hpp>
#include <hyprtoolkit/element/ColumnLayout.hpp>
#include <hyprtoolkit/element/Image.hpp>
#include <hyprtoolkit/element/Null.hpp>
#include <hyprtoolkit/element/Rectangle.hpp>
#include <hyprtoolkit/element/RowLayout.hpp>
#include <hyprtoolkit/element/Text.hpp>
#include <hyprtoolkit/window/Window.hpp>
#include <xkbcommon/xkbcommon-keysyms.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <optional>
#include <string_view>
#include <sys/mman.h>
#include <unistd.h>

namespace {
using namespace Hyprtoolkit;
using namespace Hyprutils::Memory;
using namespace picker;
using namespace std::chrono_literals;

constexpr auto Absolute = CDynamicSize::HT_SIZE_ABSOLUTE;
constexpr auto Percent = CDynamicSize::HT_SIZE_PERCENT;
constexpr auto Auto = CDynamicSize::HT_SIZE_AUTO;
constexpr size_t Columns = 3;
constexpr size_t PageSize = Columns * 2;
constexpr std::array Tabs{Kind::Window, Kind::Screen, Kind::Workspace, Kind::Region};
constexpr std::array TabLabels{"Windows", "Monitors", "Workspaces", "Region"};

CDynamicSize full() { return {Percent, Percent, {1, 1}}; }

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
        if (std::ranges::none_of(sources, [](const Source& source) { return source.kind == Kind::Window; }))
            tab = 1;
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
    CSharedPointer<IElement> content;
    CSharedPointer<CCheckboxElement> remember;
    CSharedPointer<CButtonElement> share;
    std::array<CSharedPointer<CButtonElement>, Tabs.size()> tabs;
    std::vector<Source> sources;
    std::vector<const Source*> choices;
    std::vector<CSharedPointer<CRectangleElement>> cards;
    std::optional<size_t> selected;
    size_t tab = 0;
    size_t page = 0;
    bool choosingRegion = false;
    std::string region;

    void schedulePreviews() {
        backend->addTimer(40ms, [this](auto, void*) {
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
        auto layout = CColumnLayoutBuilder::begin()->size(full())->gap(12)->commence();
        layout->setMargin(16);
        background->addChild(layout);
        layout->addChild(text("Select what to share", {CFontSize::HT_FONT_H1}));

        auto tabRow = CRowLayoutBuilder::begin()->size({Percent, Absolute, {1, 34}})->commence();
        for (size_t i = 0; i < tabs.size(); ++i) {
            tabs[i] = CButtonBuilder::begin()->label(TabLabels[i])->size({Percent, Percent, {0.25, 1.0}})
                ->onMainClick([this, i](auto) { changeTab(i); })->commence();
            tabRow->addChild(tabs[i]);
        }
        layout->addChild(tabRow);

        content = CNullBuilder::begin()->size({Percent, Absolute, {1, 1}})->commence();
        content->setGrow(true);
        layout->addChild(content);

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
        tab = index;
        page = 0;
        selected.reset();
        choices.clear();
        for (const auto& source : sources)
            if (source.kind == Tabs[tab])
                choices.push_back(&source);
        for (size_t i = 0; i < tabs.size(); ++i)
            tabs[i]->rebuild()->accent(i == tab)->commence();
        buildPage();
    }

    void center(const CSharedPointer<IElement>& element) {
        element->setPositionMode(IElement::HT_POSITION_ABSOLUTE);
        element->setPositionFlag(IElement::HT_POSITION_FLAG_CENTER, true);
    }

    void buildPage() {
        capture.clear();
        content->clearChildren();
        cards.clear();
        updateShare();
        if (Tabs[tab] == Kind::Region) {
            auto panel = CColumnLayoutBuilder::begin()->size({Auto, Auto, {1, 1}})->gap(12)->commence();
            center(panel);
            panel->addChild(text(region.empty() ? "Drag over the part of the screen you want to share." : "Region selected"));
            panel->addChild(CButtonBuilder::begin()->label(region.empty() ? "Choose region…" : "Choose another region…")
                ->onMainClick([this](auto) { chooseRegion(); })->commence());
            content->addChild(panel);
            return;
        }
        if (choices.empty()) {
            constexpr std::array messages{"No shareable windows", "No shareable monitors", "No shareable workspaces"};
            auto label = text(messages[tab]);
            center(label);
            content->addChild(label);
            return;
        }

        auto layout = CColumnLayoutBuilder::begin()->size(full())->gap(8)->commence();
        content->addChild(layout);
        const size_t end = std::min(choices.size(), (page + 1) * PageSize);
        const size_t columns = std::min(Columns, end - page * PageSize);
        const bool twoRows = end - page * PageSize > Columns;
        auto grid = CColumnLayoutBuilder::begin()->size({Percent, Absolute, {1, 1}})->gap(8)->commence();
        grid->setGrow(true);
        layout->addChild(grid);
        for (size_t index = page * PageSize; index < end;) {
            auto row = CRowLayoutBuilder::begin()->size({Percent, Percent, {1.0, twoRows ? 0.48 : 1.0}})->commence();
            const size_t rowEnd = std::min(end, index + columns);
            for (; index < rowEnd; ++index)
                row->addChild(makeCard(index, columns));
            grid->addChild(row);
        }

        if (choices.size() > PageSize) {
            auto navigation = CRowLayoutBuilder::begin()->size({Percent, Absolute, {1, 28}})->gap(8)->commence();
            navigation->addChild(CButtonBuilder::begin()->label("Previous")->enabled(page > 0)
                ->onMainClick([this](auto) { setPage(page - 1); })->commence());
            navigation->addChild(text(std::to_string(page + 1) + " / " + std::to_string((choices.size() + PageSize - 1) / PageSize)));
            navigation->addChild(CButtonBuilder::begin()->label("Next")->enabled(end < choices.size())
                ->onMainClick([this](auto) { setPage(page + 1); })->commence());
            layout->addChild(navigation);
        }
    }

    colorFn border(size_t index) {
        return [this, index] {
            const auto& colors = backend->getPalette()->m_colors;
            return selected == index ? colors.accent : colors.alternateBase;
        };
    }

    CSharedPointer<IElement> makeCard(size_t index, size_t columns) {
        const auto& source = *choices[index];
        const int rounding = backend->getPalette()->m_vars.bigRounding;
        auto card = CRectangleBuilder::begin()->size({Percent, Percent, {1.0 / columns, 1.0}})
            ->rounding(rounding)->borderThickness(2)->borderColor(border(index))
            ->color([this] { return backend->getPalette()->m_colors.base; })->commence();
        card->setMargin(4);
        cards.push_back(card);

        auto layout = CColumnLayoutBuilder::begin()->size(full())->gap(3)->commence();
        layout->setMargin(6);
        card->addChild(layout);

        auto preview = CRectangleBuilder::begin()->size({Percent, Absolute, {1, 1}})
            ->rounding(backend->getPalette()->m_vars.smallRounding)
            ->color([this] { return backend->getPalette()->m_colors.background; })->commence();
        preview->setGrow(true);
        preview->setReceivesMouse(true);
        preview->setMouseButton([this, index](auto button, bool down) {
            if (button == Input::MOUSE_BUTTON_LEFT && !down)
                select(index);
        });
        layout->addChild(preview);
        auto status = text("Loading preview…", {CFontSize::HT_FONT_SMALL});
        center(status);
        preview->addChild(status);

        auto image = CImageBuilder::begin()->size(full())->fitMode(IMAGE_FIT_MODE_CONTAIN)
            ->rounding(backend->getPalette()->m_vars.smallRounding)->sync(true)->commence();
        capture.watch(source, [preview, status, image, file = std::make_shared<PreviewFile>(), showing = false](const std::vector<uint8_t>& png) mutable {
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
        });

        auto label = CButtonBuilder::begin()->label(std::string(source.name))->ellipsize(true)
            ->noBg(true)->noBorder(true)->size({Percent, Absolute, {1, 27}})
            ->onMainClick([this, index](auto) { select(index); })->commence();
        label->setTooltip(source.detail.empty() ? std::string(source.name) : source.name + "\n" + source.detail);
        layout->addChild(label);
        return card;
    }

    void updateShare() {
        const auto enabled = Tabs[tab] == Kind::Region ? !region.empty() : selected.has_value();
        share->rebuild()->enabled(enabled)->accent(enabled)->commence();
    }

    void setPage(size_t index) {
        if (index == page || index * PageSize >= choices.size())
            return;
        page = index;
        selected.reset();
        buildPage();
    }

    void select(size_t index) {
        selected = index;
        if (const auto indexPage = index / PageSize; page != indexPage) {
            page = indexPage;
            buildPage();
        } else {
            for (size_t i = 0; i < cards.size(); ++i)
                cards[i]->rebuild()->borderColor(border(page * PageSize + i))->commence();
            updateShare();
        }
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
            buildPage();
            window->open();
        }, nullptr);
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
        const auto current = static_cast<int>(selected.value_or(page * PageSize));
        int index = current;
        switch (event.xkbKeysym) {
            case XKB_KEY_Left: --index; break;
            case XKB_KEY_Right: ++index; break;
            case XKB_KEY_Up: index -= static_cast<int>(Columns); break;
            case XKB_KEY_Down: index += static_cast<int>(Columns); break;
            default: return;
        }
        select(selected ? std::clamp(index, 0, static_cast<int>(choices.size() - 1)) : current);
    }

    void finish(bool submit) {
        if (submit) {
            const auto selection = Tabs[tab] == Kind::Region ? region : selected ? choices[*selected]->selection : std::string{};
            if (selection.empty())
                return;
            result = std::string("[SELECTION]") + (remember->state() ? "r/" : "/") + selection;
        }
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
