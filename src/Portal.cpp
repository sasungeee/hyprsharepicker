#include "Portal.hpp"

#include <array>
#include <cerrno>
#include <charconv>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <iostream>
#include <limits>
#include <optional>
#include <spawn.h>
#include <string_view>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;

namespace picker {
namespace {
std::string_view env(const char* name) {
    const auto value = std::getenv(name);
    return value ? value : "";
}

std::optional<std::string_view> take(std::string_view& text, std::string_view delimiter) {
    const auto end = text.find(delimiter);
    if (end == text.npos)
        return std::nullopt;
    const auto value = text.substr(0, end);
    text.remove_prefix(end + delimiter.size());
    return value;
}

std::optional<uint64_t> number(std::string_view text) {
    uint64_t value;
    const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (ec == std::errc{} && end == text.data() + text.size())
        return value;
    return std::nullopt;
}

std::optional<std::string_view> name(std::string_view& text) {
    const auto field = take(text, ":");
    const auto size = field ? number(*field) : std::nullopt;
    if (!size || *size == 0 || *size > text.size())
        return std::nullopt;
    const auto value = text.substr(0, *size);
    text.remove_prefix(*size);
    return value;
}

bool singleLine(std::string_view value) {
    return !value.empty() && value.find_first_of("\r\n") == value.npos;
}

void readWindows(std::vector<Source>& sources) {
    auto list = env("XDPH_WINDOW_SHARING_LIST");
    // Older portals omit the address field. It is optional for selection.
    while (!list.empty()) {
        const auto id = take(list, "[HC>]");
        const auto app = take(list, "[HT>]");
        const auto title = take(list, "[HE>]");
        if (!id || !app || !title)
            break;
        uint64_t address = 0;
        const auto nextWindow = list.find("[HC>]");
        const auto nextAddress = list.find("[HA>]");
        if (nextAddress < nextWindow || (nextAddress != list.npos && nextWindow == list.npos)) {
            if (const auto value = take(list, "[HA>]"))
                address = number(*value).value_or(0);
        }
        const auto handle = number(*id);
        if (handle && *handle != 0 && *handle <= UINT32_MAX) {
            std::string label(title->empty() ? *app : *title);
            if (label.empty())
                label = "Window";
            sources.push_back({Kind::Window, std::move(label), std::string(*app), "window:" + std::to_string(*handle), address, {}});
        }
    }
}

void readOutputs(std::vector<Source>& sources) {
    auto list = env("XDPH_OUTPUT_SHARING_LIST");
    while (!list.empty()) {
        const auto output = name(list);
        if (!output || !list.starts_with(':'))
            break;
        list.remove_prefix(1);
        const auto geometry = take(list, ";");
        if (!geometry)
            break;
        if (singleLine(*output))
            sources.push_back({Kind::Screen, std::string(*output), {}, "screen:" + std::string(*output), 0, {}});
    }
}

void readWorkspaces(std::vector<Source>& sources) {
    if (auto list = env("XDPH_WORKSPACE_SHARING_LIST_V3"); !list.empty()) {
        while (!list.empty()) {
            const auto id = take(list, "[HN>]");
            const auto title = name(list);
            if (!id || !title || !list.starts_with("[HM>]"))
                break;
            list.remove_prefix(5);
            const auto countField = take(list, ":");
            const auto count = countField ? number(*countField) : std::nullopt;
            if (!count || *count > list.size())
                break;
            std::vector<std::string> outputs;
            for (uint64_t i = 0; i < *count; ++i) {
                const auto output = name(list);
                if (!output)
                    break;
                outputs.emplace_back(*output);
            }
            if (outputs.size() != *count || !list.starts_with("[HE>]"))
                break;
            list.remove_prefix(5);
            if (const auto value = number(*id); value && *value != 0) {
                const auto detail = outputs.empty() ? std::string{} : outputs.front();
                sources.push_back({Kind::Workspace, std::string(*title), detail, "workspace-id:" + std::to_string(*value), 0, std::move(outputs)});
            }
        }
        return;
    }

    if (auto list = env("XDPH_WORKSPACE_SHARING_LIST_V2"); !list.empty()) {
        while (!list.empty()) {
            const auto title = name(list);
            if (!title || !list.starts_with(':'))
                break;
            list.remove_prefix(1);
            const auto id = take(list, ";");
            if (!id)
                break;
            if (const auto value = number(*id); value && *value != 0)
                sources.push_back({Kind::Workspace, std::string(*title), {}, "workspace-id:" + std::to_string(*value), 0, {}});
        }
        return;
    }

    auto list = env("XDPH_WORKSPACE_SHARING_LIST");
    while (const auto title = take(list, "[HN>]"))
        if (singleLine(*title))
            sources.push_back({Kind::Workspace, std::string(*title), {}, "workspace:" + std::string(*title), 0, {}});
}

bool validRegion(std::string_view result) {
    if (!singleLine(result))
        return false;
    const auto output = take(result, "@");
    if (!output || output->empty())
        return false;
    for (int i = 0; i < 4; ++i) {
        const auto field = i == 3 ? std::optional{result} : take(result, ",");
        const auto value = field ? number(*field) : std::nullopt;
        if (!value || *value > INT32_MAX || (i >= 2 && *value == 0))
            return false;
    }
    return true;
}
}

std::vector<Source> portalSources() {
    std::vector<Source> sources;
    readWindows(sources);
    readOutputs(sources);
    readWorkspaces(sources);
    return sources;
}

bool launchedByPortal() {
    return std::getenv("XDPH_WINDOW_SHARING_LIST") || std::getenv("XDPH_OUTPUT_SHARING_LIST") ||
           std::getenv("XDPH_WORKSPACE_SHARING_LIST_V3") || std::getenv("XDPH_WORKSPACE_SHARING_LIST_V2") ||
           std::getenv("XDPH_WORKSPACE_SHARING_LIST");
}

std::string selectRegion() {
    int pipe[2];
    if (pipe2(pipe, O_CLOEXEC) < 0) {
        std::cerr << "hyprsharepicker: pipe: " << std::strerror(errno) << '\n';
        return {};
    }
    // slurp interprets stdin as a list of candidate rectangles unless it is a tty.
    posix_spawn_file_actions_t actions;
    int error = posix_spawn_file_actions_init(&actions);
    const bool actionsReady = error == 0;
    if (!error)
        error = posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    if (!error)
        error = posix_spawn_file_actions_adddup2(&actions, pipe[1], STDOUT_FILENO);
    char program[] = "slurp";
    char flag[] = "-f";
    char format[] = "%o@%X,%Y,%W,%H";
    char* argv[] = {program, flag, format, nullptr};
    pid_t child;
    if (!error)
        error = posix_spawnp(&child, program, &actions, nullptr, argv, environ);
    if (actionsReady)
        posix_spawn_file_actions_destroy(&actions);
    close(pipe[1]);
    if (error) {
        std::cerr << "hyprsharepicker: slurp: " << std::strerror(error) << '\n';
        close(pipe[0]);
        return {};
    }

    std::string result;
    std::array<char, 256> buffer;
    while (result.size() < 4096) {
        const auto bytes = read(pipe[0], buffer.data(), buffer.size());
        if (bytes == -1 && errno == EINTR)
            continue;
        if (bytes <= 0)
            break;
        result.append(buffer.data(), static_cast<size_t>(bytes));
    }
    close(pipe[0]);

    int status = 0;
    pid_t waited;
    do {
        waited = waitpid(child, &status, 0);
    } while (waited < 0 && errno == EINTR);
    if (waited != child || !WIFEXITED(status) || WEXITSTATUS(status) != 0)
        return {};
    if (result.ends_with('\n'))
        result.pop_back();
    return validRegion(result) ? "region:" + result : std::string{};
}
}
