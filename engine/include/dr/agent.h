#pragma once
// Reading assistance through locally installed agent CLIs (Codex CLI, Claude Code, opencode).
//
// Approach informed by NeoRead (apps/server/internal/neoread/cli.go, claude.go, codex.go): every
// question is a fresh, tool-free, non-persistent CLI run in an empty working directory, the prompt
// (with the conversation replayed in it) goes through stdin, and only the provider's terminal
// success event plus a clean exit count as an answer. This is an independent implementation: the
// flags and event shapes below were verified against codex-cli 0.167, Claude Code 2.1 and
// opencode 1.19, and opencode (which NeoRead does not support) is configured through
// OPENCODE_CONFIG_CONTENT.
//
// Streaming: Claude Code's `-p --include-partial-messages` already prints text deltas. `codex exec
// --json` and `opencode run --format json` only print finished messages, so those two CLIs are run
// as servers instead and driven over stdio: Codex through `app-server` (JSON-RPC; `thread/start`,
// `turn/start`, deltas in `item/agentMessage/delta`, checked against the schema `codex app-server
// generate-json-schema` prints) and opencode through `acp`, the Agent Client Protocol
// (`session/new`, `session/set_config_option`, `session/prompt`, deltas in `agent_message_chunk`;
// see packages/opencode/src/acp/event.ts and config-option.ts in opencode 1.19).
//
// 豆包 (`doubao`) is driven like opencode over ACP (`doubao acp serve`), except that model and
// effort are command-line options rather than session options; its model list comes from
// `doubao model list --json`. Tencent's WorkBuddy / CodeBuddy Code (`codebuddy`) follows Claude
// Code's print / stream-json protocol (flags checked against the CodeBuddy Code CLI reference;
// it has no --effort or --disable-slash-commands, and its isolation switches are its own
// CODEBUDDY_* variables). A "custom" CLI is any other tool speaking that same protocol, run from
// a path the user configures.
//
// pi (`pi`, the pi coding agent) has its own JSON event stream: `pi -p --mode json` reads the
// prompt from stdin and prints session events, text deltas in `message_update` /
// `assistantMessageEvent.text_delta` (docs/json.md of pi 1.9). It exits 0 even when the model
// call fails, so success is the last assistant message's `stopReason` at `agent_settled`. Models
// come from its RPC mode (`--mode rpc`, `get_available_models` and `get_state`, docs/rpc-commands.md).
// pi has no built-in web tools, and its read tools are not confined to the working directory
// (they stay read-only); extensions, MCP, skills and context files are switched off.
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
namespace dr
{
enum class AgentKind
{
    Codex,
    Claude,
    OpenCode,
    Doubao,
    WorkBuddy,
    Pi,
    Custom
};
std::optional<AgentKind> agent_kind(std::string_view name);
/** The settings / protocol identifier: "codex", "claude", "opencode", "doubao", "workbuddy", "pi" or "custom". */
const char *agent_id(AgentKind kind);
/** Executable base names looked up on PATH, in order; none for the custom CLI. */
std::vector<std::string_view> agent_executables(AgentKind kind);
/** Display name for messages. */
const char *agent_label(AgentKind kind);
/** Claude Code and the CLIs that share its print / stream-json protocol. */
bool agent_streams_json(AgentKind kind);
/** Whether the CLI can search and read the web (pi has no built-in web tools). */
bool agent_supports_web(AgentKind kind);
/**
 * Throws unless `path` is a usable user-configured CLI path: absolute, without NUL, naming an
 * .exe, .cmd or .bat file. Empty means "detect automatically" and is accepted.
 */
void validate_agent_path(const std::filesystem::path &path);
/**
 * What a run may use beyond the prompt. Both are off by default, and the CLI then runs without any
 * tool. `book`: read-only file tools (read, grep, glob, list) confined to the run's working
 * directory, where the runner writes the book's plain text, so the model retrieves passages on
 * demand instead of receiving the whole book in the prompt. `web`: the CLI's web search and page
 * fetch tools.
 *
 * Codex has no separate read-only file tool: `book` keeps its shell tool, inside the read-only
 * sandbox the thread is started with (no writes, no network for commands).
 */
struct AgentTools
{
    bool book = false;
    bool web = false;
};
/** Throws for model names that are not plain identifiers; empty means the CLI's default. */
void validate_agent_model(std::string_view model);
/** Throws unless the reasoning effort is a plain word such as "high"; empty means the default. */
void validate_agent_effort(std::string_view effort);
/**
 * Arguments after the executable. They contain no shell metacharacters, so they also survive
 * an npm `.cmd` shim launched through cmd.exe. The prompt itself is written to stdin.
 * `effort` is the reasoning effort: Claude `--effort`; Codex and opencode, which run as servers,
 * receive model and effort in their protocol requests (see AgentStream::start). They are still
 * validated here. `codex_mcp_servers` are the user's configured Codex MCP servers, which are
 * switched off by name. `tools` opens the read-only book tools and web access (see AgentTools).
 */
std::vector<std::string> agent_arguments(AgentKind kind, std::string_view model, std::string_view effort = {},
                                         const std::vector<std::string> &codex_mcp_servers = {}, AgentTools tools = {});
/** Extra environment variables for the child process. */
std::vector<std::pair<std::string, std::string>> agent_environment(AgentKind kind, AgentTools tools = {});
/** Names of `[mcp_servers.<name>]` tables in a Codex config.toml, limited to safe identifiers. */
std::vector<std::string> codex_mcp_server_names(std::string_view config_toml);

struct AgentEvent
{
    enum class Type
    {
        Text,   // answer text to append
        Status, // transient progress, e.g. a retry or a book search
        Error   // the run failed; text explains why
    };
    Type type;
    std::string text;
};
/**
 * Turns one CLI's JSONL stdout into answer text, progress and failure. For Codex and opencode it
 * also holds the server side of the conversation: write `start()` to stdin, feed each stdout line
 * to `line()`, write back `take_reply()`, and end the server once `finished()`.
 */
class AgentStream
{
  public:
    explicit AgentStream(AgentKind kind) : kind_(kind) {}
    /** The servers (Codex, ACP) keep stdin open for requests; stream-json CLIs read the prompt and EOF. */
    bool interactive() const { return !agent_streams_json(kind_) && kind_ != AgentKind::Pi; }
    /**
     * The first stdin input: the prompt itself for Claude Code, the protocol's opening request for
     * the servers, which then ask the question with `model` and `effort` (empty: the CLI's
     * default). `cwd` is the process's working directory; ACP sessions need it as an absolute path.
     */
    std::string start(std::string prompt, std::string model = {}, std::string effort = {}, std::string cwd = {});
    /** Parses one stdout line; lines that are not JSON objects are ignored. */
    std::vector<AgentEvent> line(std::string_view text);
    /** Input to write back after the last `line()`, possibly empty. */
    std::string take_reply() { return std::exchange(reply_, {}); }
    /** The turn is over, either way; a server may then be ended. */
    bool finished() const { return succeeded_ || failed_; }
    /** True once the provider reported a successful end of its turn. */
    bool succeeded() const { return succeeded_ && !failed_; }
    bool failed() const { return failed_; }
    /** The failure message, or a provider error seen without a terminal event. */
    const std::string &last_error() const { return last_error_; }
    const std::string &answer() const { return answer_; }

  private:
    void append(std::vector<AgentEvent> &events, std::string text, bool new_block);
    void fail(std::vector<AgentEvent> &events, std::string message);
    void send(int id, const char *method, const std::string &params);
    /** ACP: the request after `after` (model → effort → prompt), skipping unset options. */
    void acp_next(int after);
    AgentKind kind_;
    bool succeeded_ = false;
    bool failed_ = false;
    std::string answer_;
    std::string last_error_;
    std::string last_part_;
    /** Claude Code, pi: a new assistant message (after a tool call) starts a new paragraph. */
    bool new_message_ = false;
    /** pi: how the last assistant message ended ("stop", "length", "toolUse", "error", "aborted"). */
    std::string stop_reason_;
    std::string prompt_, model_, effort_, cwd_;
    std::string session_; // Codex thread id or ACP session id
    std::string reply_;
};

/** A model an agent CLI offers; `id` is what `--model` takes. */
struct AgentModel
{
    std::string id;
    std::string name;
    std::string description;
    bool is_default = false;
    /** Reasoning efforts the model accepts, in the CLI's order; empty when it has none. */
    std::vector<std::string> efforts;
    std::string default_effort;
};
/**
 * Asks an agent CLI which models it can use, without starting a model turn (approach as in
 * NeoRead's models.go, independently implemented): Codex through `app-server` and its
 * `model/list` JSON-RPC method, Claude Code through the stream-json `initialize` control request,
 * opencode through `opencode models --verbose` (an id line, then the model as a JSON object
 * whose `variants` are its reasoning efforts), 豆包 through `doubao model list --json`. Codex and
 * the stream-json CLIs keep running as servers, so the caller writes `start()`, feeds stdout lines
 * to `line()`, writes back what it returns, and ends the process once `finished()`; opencode and
 * 豆包 just print their list and exit. pi answers `get_available_models` and `get_state` in its RPC
 * mode; models are "provider/id", and a reasoning model's efforts are pi's thinking levels minus
 * the ones its `thinkingLevelMap` marks unsupported (xhigh and max only when listed).
 */
class AgentModelProbe
{
  public:
    explicit AgentModelProbe(AgentKind kind) : kind_(kind) {}
    std::vector<std::string> arguments(const std::vector<std::string> &codex_mcp_servers = {}) const;
    /** The first stdin input. */
    std::string start() const;
    /** Whether stdin stays open for a conversation (otherwise it is closed after `start()`). */
    bool interactive() const { return kind_ != AgentKind::OpenCode && kind_ != AgentKind::Doubao; }
    /** Parses one stdout line; returns input to write back, possibly empty. */
    std::string line(std::string_view text);
    /** The answer is complete (or failed) and the process may be ended. */
    bool finished() const { return finished_ || failed_; }
    bool failed() const { return failed_; }
    const std::string &error() const { return error_; }
    /** Usable models, deduplicated, with ids that pass `validate_agent_model`. */
    std::vector<AgentModel> models() const;
    /** Ends the output: opencode's last model object closes here. */
    void end();

  private:
    std::string request(int id, const char *method, const std::string &params) const;
    AgentKind kind_;
    bool finished_ = false;
    bool failed_ = false;
    int pages_ = 0;
    /** pi: the current model and thinking level from `get_state`, and which replies arrived. */
    std::string current_model_, current_effort_;
    bool have_models_ = false, have_state_ = false;
    std::string error_;
    std::string pending_; // opencode: the JSON object being collected for the last id line
    std::vector<AgentModel> models_;
};
} // namespace dr
