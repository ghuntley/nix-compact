#pragma once

#include "session.hh"
#include "reader.hh"

#include "nix/cmd/command.hh"
#include "nix/main/shared.hh"
#include "nix/util/environment-variables.hh"
#include "nix/util/logging.hh"
#include "nix/util/terminal.hh"

#include <span>
#include <variant>

namespace nix::compact {

inline std::shared_ptr<Session> currentSession;

class CompactLogger final : public Logger
{
    std::shared_ptr<Session> session;
    std::unique_ptr<Logger> previous;
    std::mutex progressMutex;
    std::map<ActivityId, ActivityType> types;
    uint64_t built = 0, running = 0, copied = 0;
    std::string phase;

    using Value = std::variant<uint64_t, std::string>;

    static std::string field(std::span<const Field> fields, size_t index)
    {
        if (index >= fields.size()) return "";
        auto value = std::get_if<std::string>(&static_cast<const Value &>(fields[index]));
        return value ? *value : "";
    }

    static std::optional<uint64_t> integer(std::span<const Field> fields, size_t index)
    {
        if (index >= fields.size()) return {};
        auto value = std::get_if<uint64_t>(&static_cast<const Value &>(fields[index]));
        return value ? std::optional{*value} : std::nullopt;
    }

public:
    CompactLogger(std::shared_ptr<Session> session, std::unique_ptr<Logger> previous)
        : session(std::move(session)), previous(std::move(previous))
    {
        this->previous->stop();
    }

    // Upstream uses this to decide whether to attach a failed builder's tail
    // to its final ErrorInfo. Keep the tail: console streaming is suppressed.
    bool isVerbose() override { return false; }

    // Nix 2.36 logging hooks are noexcept. Session calls never throw; local
    // formatting may, so each hook falls back to archiving the raw payload.
    void log(Verbosity level, std::string_view message) noexcept override
    {
        // Nix also uses lvlError for mandatory non-error output such as the
        // "these derivations will be built" plan. ErrorInfo below is authoritative;
        // unstructured lvlError strings still need diagnostic classification.
        if (level == lvlError) session->message(0, message);
        else session->message(0, message, level == lvlWarn ? Severity::warning : Severity::routine);
    }

    void logEI(const ErrorInfo & error) noexcept override
    {
        auto severity = error.level == lvlError ? Severity::error
            : error.level == lvlWarn ? Severity::warning : Severity::routine;
        try {
            std::ostringstream output;
            showErrorInfo(output, error, loggerSettings.showTrace.get());
            session->message(0, output.str(), severity, error.msg.str());
        } catch (...) {
            try { session->message(0, error.msg.str(), severity); }
            catch (...) { session->message(0, "[nix] error message could not be formatted", severity); }
        }
    }

    void startActivity(ActivityId id, Verbosity, ActivityType type, const std::string & message,
                       std::span<const Field> fields, ActivityId) noexcept override
    {
        try {
            recordActivity(id, type, message, fields);
        } catch (...) {
            // Context is best effort; the activity message is still archived.
            if (!message.empty()) session->message(id, message, Severity::routine);
        }
    }

private:
    void recordActivity(ActivityId id, ActivityType type, const std::string & message, std::span<const Field> fields)
    {
        {
            std::lock_guard lock(progressMutex);
            if (types.size() < 4096) types[id] = type;
        }
        if (type == actBuild || type == actPostBuildHook) {
            auto name = std::filesystem::path(field(fields, 0)).filename().string();
            auto dash = name.find('-');
            if (dash != std::string::npos) name.erase(0, dash + 1);
            if (name.ends_with(".drv")) name.resize(name.size() - 4);
            session->activity(id, name.empty() ? "unnamed" : name, field(fields, 0));
        }
        if (!message.empty()) session->message(id, message, Severity::routine);
    }

public:
    void stopActivity(ActivityId id) noexcept override
    {
        try { std::lock_guard lock(progressMutex); types.erase(id); } catch (...) {}
        session->endActivity(id);
    }

    void result(ActivityId id, ResultType type, std::span<const Field> fields) noexcept override
    {
        if (type == resBuildLogLine || type == resPostBuildLogLine) {
            // Archive the received line directly from the field; no copy needed.
            if (!fields.empty())
                if (auto line = std::get_if<std::string>(&static_cast<const Value &>(fields[0])))
                    return session->message(id, *line);
            return session->message(id, "");
        }
        if (type != resSetPhase && type != resProgress) return;
        try {
            std::lock_guard lock(progressMutex);
            if (type == resSetPhase) phase = bounded(plain(field(fields, 0)), 40);
            else if (auto done = integer(fields, 0), active = integer(fields, 2); fields.size() >= 4 && done && active) {
                auto activity = types.find(id);
                if (activity == types.end()) return;
                if (activity->second == actBuilds) { built = *done; running = *active; }
                else if (activity->second == actCopyPaths) copied = *done;
                else return;
            }
            session->status(std::to_string(built) + " built, " + std::to_string(running)
                + " running, " + std::to_string(copied) + " copied" + (phase.empty() ? "" : "; phase: " + phase));
        } catch (...) { /* Progress is presentation only. */ }
    }

    void stop() override { session->stop(); }
    std::optional<char> ask(std::string_view message) override
    {
        if (!isOutputARealTerminal(StandardOutputStream::Stderr)) return {};
        writeToStderr(std::string(message) + " ");
        auto answer = trim(readLine(getStandardInput(), true));
        return answer.size() == 1 ? std::optional<char>{answer[0]} : std::nullopt;
    }
};

inline void start()
{
    std::filesystem::path directory;
    std::error_code missingHome;
    if (auto value = getEnv("NIX_BUILD_LOG_DIR")) directory = *value;
    else if (auto state = getEnv("XDG_STATE_HOME"); state && std::filesystem::path(*state).is_absolute())
        directory = std::filesystem::path(*state) / "nix/build-logs";
    // Nix builders set HOME to a nonexistent path such as /homeless-shelter;
    // creating it would break the purity check of later unsandboxed builds.
    else if (auto home = getEnv("HOME"); home && std::filesystem::path(*home).is_absolute()
             && std::filesystem::is_directory(*home, missingHome))
        directory = std::filesystem::path(*home) / ".local/state/nix/build-logs";
    else {
        writeToStderr("[nix] No build-log directory available; retaining visible output.\n");
        settings.verboseBuild = true;
        logger->setPrintBuildLogs(true);
        return;
    }
    RetentionPolicy retention;
    try {
        if (auto value = getEnv("NIX_BUILD_LOG_KEEP_DAYS")) retention.days = number(*value);
        if (auto value = getEnv("NIX_BUILD_LOG_MAX_BYTES")) retention.bytes = number(*value);
        if (retention.days > 36500) throw std::runtime_error("retention days exceeds 100 years");
    } catch (...) {
        writeToStderr("[nix] Invalid log retention setting; using 7 days and 1 GiB.\n");
        retention = {};
    }
    // Stop the upstream terminal redraw before printing the suppression notice.
    logger->stop();
    currentSession = std::make_shared<Session>(directory, [](std::string_view output) { writeToStderr(output); }, retention);
    // Request all builder lines using the existing daemon protocol. Filtering
    // happens only after capture; this does not change worker verbosity itself.
    settings.verboseBuild = true;
    // Nix 2.36 owns the global logger as a released raw pointer; follow upstream.
    logger = std::make_unique<CompactLogger>(currentSession, std::unique_ptr<Logger>(logger)).release();
}

inline void finish(int result) noexcept
{
    if (currentSession) currentSession->finish(result);
}

struct CmdBuildLog : Command
{
    std::string path;
    std::vector<std::string> options;

    CmdBuildLog()
    {
        expectArgs({.label = "log", .handler = {&path}});
        for (const std::string flag : {"lines", "from-line", "limit", "context", "byte-offset", "tail", "after", "diagnostic", "build", "activity", "format"}) {
            addFlag({.longName = flag, .description = "Select bounded build-log output (see command help).",
                .labels = {"value"}, .handler = {[this, flag](std::string value) {
                    options.push_back("--" + flag); options.push_back(std::move(value));
                }}});
        }
        for (const std::string flag : {"diagnostics", "all"}) {
            addFlag({.longName = flag, .description = flag == "all" ? "Explicitly remove output limits." : "List diagnostic references.",
                .handler = {[this, flag]() { options.push_back("--" + flag); }}});
        }
    }

    std::string description() override { return "read bounded, numbered evidence from a compact build session"; }

    std::string doc() override
    {
        return R"(
# Description

Read a private compact build archive. L identifiers refer to received physical
log lines; D identifiers refer to diagnostic candidates, not build failures.
Output defaults to 100 lines and 8 KiB. Continuation commands preserve selection.

Use `--diagnostics` to list candidates, `--diagnostic D1 --context 40` for an
activity-scoped excerpt, `--lines 100:200`, `--from-line 100`, or `--tail 100`.
`--build NAME` filters build identity; global line identifiers retain gaps.
`--limit N` limits rows, `--after D1` pages diagnostic summaries, and
`--byte-offset N` resumes within an oversized rendered line. `--format original`
returns received payload bytes without line labels. `--all` explicitly removes
output budgets. A session without a completion footer is incomplete or running.
)";
    }

    void run() override
    {
        options.insert(options.begin(), path);
        try {
            logger->stop();
            readLog(readOptions(options),
                [](std::string_view output) { writeFull(getStandardOutput(), output); },
                [](std::string_view output) { writeToStderr(output); });
        } catch (const std::exception & error) {
            throw Error("build-log: %s", error.what());
        }
    }
};

inline auto registeredBuildLog = registerCommand<CmdBuildLog>("build-log");

} // namespace nix::compact
