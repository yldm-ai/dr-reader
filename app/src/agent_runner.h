#pragma once
#include "dr/agent.h"
#include <condition_variable>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>
namespace dr
{
/** Where an agent CLI was found; `.cmd` shims (npm installs) run through cmd.exe. */
struct AgentExecutable
{
    AgentKind kind;
    std::filesystem::path path;
};
/** A file written into a run's working directory before the CLI starts; `path` is relative. */
struct AgentFile
{
    std::string path;
    std::string content;
};
/** An agent run's progress, delivered on a background thread. */
struct AgentUpdate
{
    std::string request;
    enum class Type
    {
        Text,
        Status,
        Done,
        Error
    } type;
    std::string text;
};

/**
 * Runs agent CLIs as hidden child processes. Each run gets an empty temporary working directory
 * and a job object, so cancelling, timing out or closing the app also ends the CLI's own
 * children (node, MCP helpers).
 */
class AgentRunner
{
  public:
    using Sink = std::function<void(const AgentUpdate &)>;
    explicit AgentRunner(Sink sink);
    ~AgentRunner();
    AgentRunner(const AgentRunner &) = delete;
    AgentRunner &operator=(const AgentRunner &) = delete;

    /**
     * Looks the CLI up on the current and the registry PATH plus common install folders. A
     * non-empty `configured` path (see validate_agent_path) is used instead of the search, and
     * only if it names an existing file; the custom CLI is found only that way.
     */
    static std::optional<AgentExecutable> find(AgentKind kind, const std::filesystem::path &configured = {});
    /**
     * Starts a run; updates for `request` follow through the sink and end with Done or Error.
     * `files` (the book's text for book search) are written into the run's working directory,
     * which is removed with them when the run ends. Throws if `request` was cancelled already.
     */
    void start(const std::string &request, const AgentExecutable &agent, const std::string &model,
               const std::string &effort, const std::string &prompt, AgentTools tools = {},
               std::vector<AgentFile> files = {});
    /** Stops a run; a request that has not started yet is refused when it does. */
    void cancel(const std::string &request);
    /** Longest a single answer may take before the CLI is stopped. */
    static constexpr unsigned long timeout_ms = 15 * 60 * 1000;

    /** Models and an error message (empty on success), delivered on a background thread. */
    using ModelsSink = std::function<void(std::vector<AgentModel> models, std::string error)>;
    /** Asks the CLI which models it offers; no model turn is started. */
    void list_models(const AgentExecutable &agent, ModelsSink done);
    /** opencode may refresh its catalog from the network on the first query. */
    static constexpr unsigned long model_timeout_ms = 45 * 1000;

  private:
    struct Run;
    void execute(std::shared_ptr<Run> run, AgentExecutable agent, std::string model, std::string effort, std::string prompt,
                 AgentTools tools, std::vector<AgentFile> files);
    Sink sink_;
    std::mutex mutex_;
    std::condition_variable idle_;
    std::map<std::string, std::shared_ptr<Run>> runs_;
    /** Requests cancelled before they started (book search prepares its files first). */
    std::vector<std::string> cancelled_early_;
    unsigned model_queries_ = 0;
};
} // namespace dr
