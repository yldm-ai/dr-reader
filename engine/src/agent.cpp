#include "dr/agent.h"
#include <nlohmann/json.hpp>
#include <algorithm>
#include <cctype>
#include <stdexcept>
namespace dr
{
using Json = nlohmann::json;
namespace
{
bool identifier(std::string_view value)
{
    return !value.empty() && value.size() <= 64 && std::all_of(value.begin(), value.end(), [](unsigned char c) {
        return std::isalnum(c) || c == '_' || c == '-';
    });
}
std::string string_at(const Json &object, const char *key)
{
    if (!object.is_object()) return {};
    auto found = object.find(key);
    return found != object.end() && found->is_string() ? found->get<std::string>() : std::string();
}
const Json &child(const Json &object, const char *key)
{
    static const Json empty = Json::object();
    if (!object.is_object()) return empty;
    auto found = object.find(key);
    return found != object.end() ? *found : empty;
}
} // namespace

std::optional<AgentKind> agent_kind(std::string_view name)
{
    if (name == "codex") return AgentKind::Codex;
    if (name == "claude") return AgentKind::Claude;
    if (name == "opencode") return AgentKind::OpenCode;
    if (name == "doubao") return AgentKind::Doubao;
    if (name == "workbuddy") return AgentKind::WorkBuddy;
    if (name == "pi") return AgentKind::Pi;
    if (name == "custom") return AgentKind::Custom;
    return std::nullopt;
}
const char *agent_id(AgentKind kind)
{
    switch (kind)
    {
    case AgentKind::Codex: return "codex";
    case AgentKind::Claude: return "claude";
    case AgentKind::OpenCode: return "opencode";
    case AgentKind::Doubao: return "doubao";
    case AgentKind::WorkBuddy: return "workbuddy";
    case AgentKind::Pi: return "pi";
    case AgentKind::Custom: return "custom";
    }
    return "custom";
}
std::vector<std::string_view> agent_executables(AgentKind kind)
{
    switch (kind)
    {
    // WorkBuddy installs CodeBuddy Code, whose command is `codebuddy`.
    case AgentKind::WorkBuddy: return {"codebuddy", "workbuddy"};
    case AgentKind::Custom: return {};
    default: return {agent_id(kind)};
    }
}
const char *agent_label(AgentKind kind)
{
    switch (kind)
    {
    case AgentKind::Codex: return "Codex";
    case AgentKind::Claude: return "Claude Code";
    case AgentKind::OpenCode: return "opencode";
    case AgentKind::Doubao: return "豆包";
    case AgentKind::WorkBuddy: return "WorkBuddy";
    case AgentKind::Pi: return "pi";
    case AgentKind::Custom: return "自定义 CLI";
    }
    return "自定义 CLI";
}
bool agent_streams_json(AgentKind kind)
{
    return kind == AgentKind::Claude || kind == AgentKind::WorkBuddy || kind == AgentKind::Custom;
}
bool agent_supports_web(AgentKind kind)
{
    return kind != AgentKind::Pi;
}
void validate_agent_path(const std::filesystem::path &path)
{
    if (path.empty()) return;
    auto extension = path.extension().wstring();
    std::transform(extension.begin(), extension.end(), extension.begin(), [](wchar_t c) { return c < 128 ? static_cast<wchar_t>(std::tolower(c)) : c; });
    if (path.native().size() > 1024 || path.native().find(L'\0') != std::wstring::npos || !path.is_absolute() ||
        (extension != L".exe" && extension != L".cmd" && extension != L".bat"))
        throw std::runtime_error("CLI 路径须为 .exe、.cmd 或 .bat 文件的绝对路径");
}
void validate_agent_model(std::string_view model)
{
    // Provider/model ids such as "anthropic/claude-sonnet-5", "gpt-6.1" or "opus[1m]"; nothing a
    // shell or cmd.exe would interpret.
    if (model.size() > 128 || !std::all_of(model.begin(), model.end(), [](unsigned char c) {
            return std::isalnum(c) || std::string_view("._:/@+-[]").find(static_cast<char>(c)) != std::string_view::npos;
        }))
        throw std::runtime_error("模型名称只能包含字母、数字和 . _ : / @ + - [ ]");
}
void validate_agent_effort(std::string_view effort)
{
    if (!effort.empty() && (effort.size() > 32 || !identifier(effort)))
        throw std::runtime_error("思考强度只能包含字母、数字、_ 和 -");
}
std::vector<std::string> agent_arguments(AgentKind kind, std::string_view model, std::string_view effort,
                                         const std::vector<std::string> &codex_mcp_servers, AgentTools tools)
{
    validate_agent_model(model);
    validate_agent_effort(effort);
    std::vector<std::string> args;
    switch (kind)
    {
    case AgentKind::Claude:
    case AgentKind::WorkBuddy:
    case AgentKind::Custom:
    {
        // No built-in tools unless the reader allowed them, no MCP servers, no project settings
        // or slash commands, and nothing written to the user's session list. User settings stay
        // on: they may hold the API key, gateway or default model the CLI is configured with.
        // Read, Grep and Glob need no approval inside the working directory and ask outside it,
        // which --print mode denies; they are deliberately not pre-approved, since a bare "Read"
        // allow rule would approve every path. The web tools ask every time, so they are.
        // CodeBuddy Code shares these flags and tool names but has no --disable-slash-commands
        // or --effort; a custom CLI only gets the flags common to both.
        std::string list;
        if (tools.book) list += "Read,Grep,Glob";
        if (tools.web) list += std::string(list.empty() ? "" : ",") + "WebSearch,WebFetch";
        args = {"-p", "--output-format", "stream-json", "--verbose", "--include-partial-messages",
                "--tools", list, "--strict-mcp-config", "--setting-sources", "user", "--no-session-persistence"};
        if (kind == AgentKind::Claude) args.push_back("--disable-slash-commands");
        if (tools.web) args.insert(args.end(), {"--allowedTools", "WebSearch,WebFetch"});
        if (!model.empty()) args.insert(args.end(), {"--model", std::string(model)});
        if (!effort.empty() && kind != AgentKind::WorkBuddy) args.insert(args.end(), {"--effort", std::string(effort)});
        break;
    }
    case AgentKind::Codex:
    {
        // `codex app-server` keeps the user's config (model, provider); the thread itself is
        // started read-only, ephemeral and without approvals (AgentStream). Tool features are
        // switched off here. Feature names change between releases; unknown ones are ignored, and
        // the read-only sandbox stays the guard. Values are bare words: Codex reads a value that
        // is not valid TOML as a string. Book search keeps the shell (Codex reads files through
        // it); web access turns on live web search.
        args = {"app-server", "--listen", "stdio://", "-c", "approval_policy=never", "-c",
                tools.web ? "web_search=live" : "web_search=disabled", "-c", "project_doc_max_bytes=0", "-c", "notify=[]"};
        std::vector<const char *> off{"hooks", "plugins", "apps", "multi_agent", "code_mode", "view_image",
                                      "image_generation", "browser_use", "computer_use"};
        // Codex 0.172 runs shell commands through the code-mode host; book search needs both.
        if (!tools.book) off.insert(off.begin(), {"shell_tool", "unified_exec", "code_mode_host"});
        for (auto feature : off)
            args.insert(args.end(), {"-c", std::string("features.") + feature + "=false"});
        for (auto &name : codex_mcp_servers)
            if (identifier(name)) args.insert(args.end(), {"-c", "mcp_servers." + name + ".enabled=false"});
        break;
    }
    case AgentKind::OpenCode:
        // The Agent Client Protocol server; tools and permissions are switched off through
        // OPENCODE_CONFIG_CONTENT, model and variant are session options.
        args = {"acp"};
        break;
    case AgentKind::Doubao:
        // 豆包's ACP server in plan mode: it may read but not change anything, and the reader
        // declines every permission request it still sends (AgentStream::line).
        args = {"acp", "serve", "--permission-mode", "plan"};
        if (!model.empty()) args.insert(args.end(), {"--model", std::string(model)});
        if (!effort.empty()) args.insert(args.end(), {"--effort", std::string(effort)});
        break;
    case AgentKind::Pi:
        // Print mode with the JSON event stream, nothing saved, and none of the user's extensions,
        // MCP servers, skills, prompt templates or AGENTS.md / CLAUDE.md; project-local files are
        // not trusted and no update check runs. Book search opens only pi's read-only tools; pi
        // has no web tools, so `tools.web` has nothing to open. Its settings and auth stay on:
        // they hold the user's providers, keys and default model.
        args = {"-p", "--mode", "json", "--no-session", "--no-extensions", "--no-mcp", "--no-skills",
                "--no-prompt-templates", "--no-context-files", "--no-themes", "--no-approve", "--offline"};
        if (tools.book) args.insert(args.end(), {"--tools", "read,grep,find,ls"});
        else args.push_back("--no-tools");
        if (!model.empty()) args.insert(args.end(), {"--model", std::string(model)});
        if (!effort.empty()) args.insert(args.end(), {"--thinking", std::string(effort)});
        break;
    }
    return args;
}
std::vector<std::pair<std::string, std::string>> agent_environment(AgentKind kind, AgentTools tools)
{
    switch (kind)
    {
    case AgentKind::Claude:
    case AgentKind::Custom:
        // The user's CLAUDE.md and auto memory describe their coding work, not this book.
        return {{"CLAUDE_CODE_DISABLE_CLAUDE_MDS", "1"}, {"CLAUDE_CODE_DISABLE_AUTO_MEMORY", "1"}, {"NO_COLOR", "1"}};
    case AgentKind::WorkBuddy:
        // CodeBuddy Code's own switches: no auto memory, no CODEBUDDY.md / AGENTS.md from the
        // folders above the empty working directory, and no Git Bash prompt on Windows.
        return {{"CODEBUDDY_DISABLE_AUTO_MEMORY", "1"}, {"CODEBUDDY_CODE_DISABLE_AUTO_MEMORY", "1"},
                {"CODEBUDDY_DISABLE_PARENT_MEMORY", "1"}, {"CODEBUDDY_SKIP_GIT_BASH_CHECK", "1"}, {"NO_COLOR", "1"}};
    case AgentKind::OpenCode:
    {
        // Inline config overrides the user's: every tool off and every permission denied except
        // the ones this run allows, no MCP. Files outside the working directory stay denied
        // (external_directory falls under "*").
        Json enabled{{"*", false}}, permission{{"*", "deny"}};
        std::vector<const char *> allowed;
        if (tools.book) allowed.insert(allowed.end(), {"read", "grep", "glob", "list"});
        if (tools.web) allowed.insert(allowed.end(), {"webfetch", "websearch"});
        for (auto name : allowed)
        {
            enabled[name] = true;
            permission[name] = "allow";
        }
        std::vector<std::pair<std::string, std::string>> env{
            {"OPENCODE_CONFIG_CONTENT",
             Json{{"tools", enabled}, {"permission", permission}, {"mcp", Json::object()}, {"share", "disabled"}, {"autoupdate", false}}.dump()},
            {"NO_COLOR", "1"}};
        // opencode offers websearch (through Exa) only to its own provider unless this is set.
        if (tools.web) env.emplace_back("OPENCODE_ENABLE_EXA", "1");
        return env;
    }
    default: return {{"NO_COLOR", "1"}};
    }
}
std::vector<std::string> codex_mcp_server_names(std::string_view config)
{
    std::vector<std::string> names;
    size_t start = 0;
    while (start <= config.size())
    {
        auto end = config.find('\n', start);
        auto line = config.substr(start, end == config.npos ? config.npos : end - start);
        start = end == config.npos ? config.size() + 1 : end + 1;
        auto first = line.find_first_not_of(" \t");
        if (first == line.npos || !line.substr(first).starts_with("[mcp_servers.")) continue;
        auto name = line.substr(first + 13);
        std::string value;
        if (!name.empty() && (name[0] == '"' || name[0] == '\''))
        {
            auto close = name.find(name[0], 1);
            if (close == name.npos) continue;
            value = std::string(name.substr(1, close - 1));
        }
        else value = std::string(name.substr(0, name.find_first_of(".] \t")));
        if (identifier(value) && std::find(names.begin(), names.end(), value) == names.end()) names.push_back(value);
    }
    return names;
}

void AgentStream::append(std::vector<AgentEvent> &events, std::string text, bool new_block)
{
    if (text.empty()) return;
    // Separate messages (Codex items, opencode parts) by a blank line, as Markdown paragraphs.
    if (new_block && !answer_.empty()) text = "\n\n" + text;
    answer_ += text;
    events.push_back({AgentEvent::Type::Text, std::move(text)});
}
void AgentStream::fail(std::vector<AgentEvent> &events, std::string message)
{
    if (failed_) return;
    failed_ = true;
    if (message.empty()) message = std::string(agent_label(kind_)) + " 返回了错误";
    last_error_ = message;
    events.push_back({AgentEvent::Type::Error, std::move(message)});
}
// Request ids of the two server conversations, in the order they are sent.
namespace
{
enum CodexRequest
{
    CodexInitialize = 1,
    CodexThread,
    CodexTurn
};
enum AcpRequest
{
    AcpInitialize = 1,
    AcpSession,
    AcpModel,
    AcpEffort,
    AcpPrompt
};
std::string rpc_error(const Json &error)
{
    auto message = string_at(error, "message");
    // opencode puts the provider's explanation in data.message; Codex has no data.
    auto detail = string_at(child(error, "data"), "message");
    if (!detail.empty() && detail != message) message = message.empty() ? detail : message + "：" + detail;
    return message;
}
} // namespace

void AgentStream::send(int id, const char *method, const std::string &params)
{
    reply_ += Json{{"jsonrpc", "2.0"}, {"id", id}, {"method", method}, {"params", Json::parse(params)}}.dump() + "\n";
}
std::string AgentStream::start(std::string prompt, std::string model, std::string effort, std::string cwd)
{
    validate_agent_model(model);
    validate_agent_effort(effort);
    prompt_ = std::move(prompt);
    model_ = std::move(model);
    effort_ = std::move(effort);
    cwd_ = std::move(cwd);
    switch (kind_)
    {
    case AgentKind::Claude:
    case AgentKind::WorkBuddy:
    case AgentKind::Pi:
    case AgentKind::Custom: return std::exchange(prompt_, {});
    case AgentKind::Codex:
        send(CodexInitialize, "initialize", R"({"clientInfo":{"name":"dr-reader","version":"0.1.0"},"capabilities":{}})");
        break;
    case AgentKind::OpenCode:
    case AgentKind::Doubao:
        // The client offers nothing back: no file system and no terminal.
        send(AcpInitialize, "initialize",
             R"({"protocolVersion":1,"clientCapabilities":{"fs":{"readTextFile":false,"writeTextFile":false},"terminal":false},)"
             R"("clientInfo":{"name":"dr-reader","version":"0.1.0"}})");
        break;
    }
    return take_reply();
}
void AgentStream::acp_next(int after)
{
    // 豆包 took model and effort on its command line (agent_arguments).
    const bool options = kind_ == AgentKind::OpenCode;
    if (options && after < AcpModel && !model_.empty())
        send(AcpModel, "session/set_config_option", Json{{"sessionId", session_}, {"configId", "model"}, {"value", model_}}.dump());
    else if (options && after < AcpEffort && !effort_.empty())
        send(AcpEffort, "session/set_config_option", Json{{"sessionId", session_}, {"configId", "effort"}, {"value", effort_}}.dump());
    else
        send(AcpPrompt, "session/prompt",
             Json{{"sessionId", session_}, {"prompt", Json::array({{{"type", "text"}, {"text", std::exchange(prompt_, {})}}})}}.dump());
}
std::vector<AgentEvent> AgentStream::line(std::string_view text)
{
    std::vector<AgentEvent> events;
    auto event = Json::parse(text, nullptr, false);
    if (event.is_discarded() || !event.is_object() || finished()) return events;
    const auto type = string_at(event, "type");
    // The servers speak JSON-RPC: requests and notifications carry a method, responses an id.
    const auto method = string_at(event, "method");
    const bool has_id = event.contains("id") && !event["id"].is_null();
    const auto &params = child(event, "params");
    if (interactive() && !method.empty() && has_id)
    {
        // Requests from the server. The ACP servers ask before running a tool: decline. Anything
        // else is an operation this client does not offer.
        if ((kind_ == AgentKind::OpenCode || kind_ == AgentKind::Doubao) && method == "session/request_permission")
            reply_ += Json{{"jsonrpc", "2.0"}, {"id", event["id"]}, {"result", {{"outcome", {{"outcome", "cancelled"}}}}}}.dump() + "\n";
        else
            reply_ += Json{{"jsonrpc", "2.0"}, {"id", event["id"]},
                           {"error", {{"code", -32601}, {"message", "dr-reader only asks questions"}}}}.dump() + "\n";
        return events;
    }
    const int id = interactive() && method.empty() && has_id && event["id"].is_number_integer() ? event["id"].get<int>() : 0;
    if (id && event.contains("error") && !event["error"].is_null())
    {
        fail(events, rpc_error(child(event, "error")));
        return events;
    }
    const auto &result = child(event, "result");
    switch (kind_)
    {
    case AgentKind::Claude:
    case AgentKind::WorkBuddy:
    case AgentKind::Custom:
    {
        // Subagent output never reaches the answer.
        if (event.contains("parent_tool_use_id") && !event["parent_tool_use_id"].is_null()) break;
        if (type == "stream_event")
        {
            const auto &inner = child(event, "event");
            const auto inner_type = string_at(inner, "type");
            const auto &block = child(inner, "content_block");
            auto add_text = [&](std::string value) {
                if (value.empty()) return;
                append(events, std::move(value), std::exchange(new_message_, false));
            };
            // Each model step after a tool call is a new message: a new paragraph.
            if (inner_type == "message_start") new_message_ = true;
            else if (inner_type == "content_block_delta" && string_at(child(inner, "delta"), "type") == "text_delta")
                add_text(string_at(child(inner, "delta"), "text"));
            else if (inner_type == "content_block_start" && string_at(block, "type") == "text")
                add_text(string_at(block, "text"));
            else if (inner_type == "content_block_start" && string_at(block, "type") == "tool_use")
            {
                const auto name = string_at(block, "name");
                events.push_back({AgentEvent::Type::Status, name == "WebSearch" ? "正在联网搜索…"
                                                            : name == "WebFetch" ? "正在读取网页…"
                                                                                 : "正在检索全书…"});
            }
        }
        else if (type == "system" && string_at(event, "subtype") == "api_retry")
        {
            auto attempt = event.value("attempt", 0);
            events.push_back({AgentEvent::Type::Status, "模型服务暂时不可用，正在重试（第 " + std::to_string(attempt) + " 次）"});
        }
        else if (type == "result")
        {
            // The final `result` repeats the streamed text; it only decides success.
            if (event.value("is_error", false) || string_at(event, "subtype") != "success")
                fail(events, string_at(event, "result"));
            else
            {
                if (answer_.empty()) append(events, string_at(event, "result"), false);
                succeeded_ = true;
            }
        }
        else if (type == "error") last_error_ = string_at(child(event, "error"), "message");
        break;
    }
    case AgentKind::Pi:
    {
        const auto &message = child(event, "message");
        const bool assistant = string_at(message, "role") == "assistant";
        if (type == "message_start" && assistant) new_message_ = true;
        else if (type == "message_update")
        {
            // Thinking deltas stay out of the answer; each assistant message is a new paragraph.
            const auto &update = child(event, "assistantMessageEvent");
            if (string_at(update, "type") == "text_delta")
                if (auto delta = string_at(update, "delta"); !delta.empty()) append(events, std::move(delta), std::exchange(new_message_, false));
        }
        else if (type == "message_end" && assistant)
        {
            stop_reason_ = string_at(message, "stopReason");
            if (stop_reason_ == "error" || stop_reason_ == "aborted") last_error_ = string_at(message, "errorMessage");
        }
        else if (type == "tool_execution_start") events.push_back({AgentEvent::Type::Status, "正在检索全书…"});
        else if (type == "auto_retry_start")
        {
            auto attempt = event.value("attempt", 0);
            events.push_back({AgentEvent::Type::Status, "模型服务暂时不可用，正在重试（第 " + std::to_string(attempt) + " 次）"});
        }
        else if (type == "auto_retry_end" && !event.value("success", true)) last_error_ = string_at(event, "finalError");
        else if (type == "agent_settled")
        {
            // pi has no more automatic work: the last assistant message decides.
            if (event.value("aborted", false)) fail(events, "已停止回答");
            else if (stop_reason_ == "stop" || stop_reason_ == "length") succeeded_ = true;
            else fail(events, !last_error_.empty() ? last_error_ : "pi 没有完成回答");
        }
        break;
    }
    case AgentKind::Codex:
    {
        if (id == CodexInitialize)
        {
            reply_ += Json{{"method", "initialized"}, {"params", Json::object()}}.dump() + "\n";
            Json thread{{"approvalPolicy", "never"}, {"sandbox", "read-only"}, {"ephemeral", true}};
            if (!model_.empty()) thread["model"] = model_;
            send(CodexThread, "thread/start", thread.dump());
        }
        else if (id == CodexThread)
        {
            session_ = string_at(child(result, "thread"), "id");
            if (session_.empty()) return fail(events, "Codex 没有创建对话"), events;
            Json turn{{"threadId", session_},
                      {"input", Json::array({{{"type", "text"}, {"text", std::exchange(prompt_, {})}, {"text_elements", Json::array()}}})}};
            if (!effort_.empty()) turn["effort"] = effort_;
            send(CodexTurn, "turn/start", turn.dump());
        }
        else if (method == "item/agentMessage/delta")
        {
            // Each agent message is its own item; a new item starts a new paragraph.
            auto item = string_at(params, "itemId");
            append(events, string_at(params, "delta"), item != last_part_);
            last_part_ = item;
        }
        else if (method == "item/started")
        {
            // Tool items while the book or the web is searched.
            const auto item = string_at(child(params, "item"), "type");
            if (item == "commandExecution") events.push_back({AgentEvent::Type::Status, "正在检索全书…"});
            else if (item == "webSearch") events.push_back({AgentEvent::Type::Status, "正在联网搜索…"});
        }
        else if (method == "turn/completed")
        {
            const auto &turn = child(params, "turn");
            const auto status = string_at(turn, "status");
            if (status == "completed") succeeded_ = true;
            else
            {
                auto message = string_at(child(turn, "error"), "message");
                fail(events, !message.empty() ? message : !last_error_.empty() ? last_error_
                                                 : status == "interrupted"    ? "Codex 中断了回答"
                                                                              : std::string());
            }
        }
        else if (method == "error")
        {
            // A retried error is progress; a final one explains the failed turn that follows.
            last_error_ = string_at(child(params, "error"), "message");
            if (!last_error_.empty() && params.value("willRetry", false)) events.push_back({AgentEvent::Type::Status, last_error_});
        }
        break;
    }
    case AgentKind::OpenCode:
    case AgentKind::Doubao:
    {
        if (id == AcpInitialize) send(AcpSession, "session/new", Json{{"cwd", cwd_}, {"mcpServers", Json::array()}}.dump());
        else if (id == AcpSession)
        {
            session_ = string_at(result, "sessionId");
            if (session_.empty()) return fail(events, std::string(agent_label(kind_)) + " 没有创建会话"), events;
            acp_next(AcpSession);
        }
        else if (id == AcpModel || id == AcpEffort) acp_next(id);
        else if (id == AcpPrompt)
        {
            // The prompt answers after the turn's last update.
            const auto reason = string_at(result, "stopReason");
            if (reason == "end_turn" || reason == "max_tokens" || reason == "max_turn_requests") succeeded_ = true;
            else fail(events, reason == "refusal" ? "模型拒绝回答这个问题" : reason == "cancelled" ? "已停止回答"
                                                                     : std::string(agent_label(kind_)) + " 没有完成回答");
        }
        else if (method == "session/update")
        {
            const auto &update = child(params, "update");
            const auto &content = child(update, "content");
            if (string_at(update, "sessionUpdate") == "agent_message_chunk" && string_at(content, "type") == "text")
            {
                // Each assistant message (one per model step) starts a new paragraph.
                auto message = string_at(update, "messageId");
                append(events, string_at(content, "text"), message != last_part_);
                last_part_ = message;
            }
            else if (string_at(update, "sessionUpdate") == "tool_call")
            {
                // ACP tool kinds: fetch for web pages and search, read/search for files.
                const auto tool = string_at(update, "kind");
                const auto title = string_at(update, "title");
                const bool web = tool == "fetch" || title.find("web") != title.npos || title.find("Web") != title.npos;
                events.push_back({AgentEvent::Type::Status, web ? "正在联网搜索…" : "正在检索全书…"});
            }
        }
        break;
    }
    }
    return events;
}

std::vector<std::string> AgentModelProbe::arguments(const std::vector<std::string> &codex_mcp_servers) const
{
    std::vector<std::string> args;
    switch (kind_)
    {
    case AgentKind::Codex:
        // Only the protocol starts; no thread or turn is created. Hooks, plugins and the user's
        // MCP servers stay off as in agent_arguments.
        args = {"app-server", "--listen", "stdio://", "-c", "features.hooks=false", "-c", "features.plugins=false"};
        for (auto &name : codex_mcp_servers)
            if (identifier(name)) args.insert(args.end(), {"-c", "mcp_servers." + name + ".enabled=false"});
        break;
    case AgentKind::Claude:
    case AgentKind::WorkBuddy:
    case AgentKind::Custom:
        args = {"-p", "--input-format", "stream-json", "--output-format", "stream-json", "--verbose",
                "--tools", "", "--strict-mcp-config", "--setting-sources", "user", "--no-session-persistence"};
        if (kind_ == AgentKind::Claude) args.push_back("--disable-slash-commands");
        break;
    case AgentKind::OpenCode: args = {"models", "--verbose"}; break;
    case AgentKind::Doubao: args = {"model", "list", "--json"}; break;
    case AgentKind::Pi:
        args = {"--mode", "rpc", "--no-session", "--no-tools", "--no-extensions", "--no-mcp", "--no-skills",
                "--no-prompt-templates", "--no-context-files", "--no-themes", "--no-approve", "--offline"};
        break;
    }
    return args;
}
std::string AgentModelProbe::request(int id, const char *method, const std::string &params) const
{
    return Json{{"jsonrpc", "2.0"}, {"id", id}, {"method", method}, {"params", Json::parse(params)}}.dump() + "\n";
}
std::string AgentModelProbe::start() const
{
    switch (kind_)
    {
    case AgentKind::Codex:
        return request(1, "initialize", R"({"clientInfo":{"name":"dr-reader","version":"0.1.0"},"capabilities":{}})");
    case AgentKind::Claude:
    case AgentKind::WorkBuddy:
    case AgentKind::Custom:
        return R"({"type":"control_request","request_id":"models","request":{"subtype":"initialize"}})"
               "\n";
    case AgentKind::Pi:
        return R"({"id":"models","type":"get_available_models"})"
               "\n"
               R"({"id":"state","type":"get_state"})"
               "\n";
    default: return {};
    }
}
std::string AgentModelProbe::line(std::string_view text)
{
    if (finished()) return {};
    if (kind_ == AgentKind::OpenCode)
    {
        // "provider/model" on its own line, then (with --verbose) the model as a JSON object that
        // opens with "{" and closes with "}" at the start of a line.
        while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back()))) text.remove_suffix(1);
        if (!pending_.empty())
        {
            pending_.append(text).push_back('\n');
            if (text == "}") end();
            return {};
        }
        if (text == "{" && !models_.empty())
        {
            pending_ = "{\n";
            return {};
        }
        while (!text.empty() && std::isspace(static_cast<unsigned char>(text.front()))) text.remove_prefix(1);
        if (text.find('/') != text.npos && text.find_first_of(" {}\"") == text.npos)
            models_.push_back({std::string(text), std::string(text), {}, false});
        return {};
    }
    if (kind_ == AgentKind::Doubao)
    {
        // One JSON document, possibly pretty-printed over several lines: collect it until it parses.
        pending_.append(text).push_back('\n');
        if (pending_.size() > (4u << 20))
        {
            failed_ = true;
            error_ = "豆包返回的模型列表过长";
            return {};
        }
        auto message = Json::parse(pending_, nullptr, false);
        if (message.is_discarded() || !message.is_object()) return {};
        pending_.clear();
        if (message.value("is_error", false))
        {
            failed_ = true;
            error_ = string_at(message, "result");
            return {};
        }
        const auto &entries = child(child(message, "result"), "models");
        for (auto &entry : entries.is_array() ? entries : Json::array())
        {
            AgentModel model{string_at(entry, "id"), string_at(entry, "name"), string_at(entry, "description"),
                             entry.value("is_default", false)};
            const auto &efforts = child(entry, "efforts");
            for (auto &effort : efforts.is_array() ? efforts : Json::array())
                if (effort.is_string()) model.efforts.push_back(effort.get<std::string>());
            model.default_effort = string_at(entry, "default_effort");
            models_.push_back(std::move(model));
        }
        finished_ = true;
        return {};
    }
    auto message = Json::parse(text, nullptr, false);
    if (message.is_discarded() || !message.is_object()) return {};
    if (kind_ == AgentKind::Pi)
    {
        if (string_at(message, "type") != "response") return {};
        const auto request = string_at(message, "id");
        if (request != "models" && request != "state") return {};
        if (!message.value("success", false))
        {
            failed_ = true;
            error_ = string_at(message, "error");
            return {};
        }
        const auto &data = child(message, "data");
        auto qualified = [](const Json &model) {
            auto provider = string_at(model, "provider"), id = string_at(model, "id");
            return provider.empty() || id.empty() ? id : provider + "/" + id;
        };
        if (request == "state")
        {
            current_model_ = qualified(child(data, "model"));
            current_effort_ = string_at(data, "thinkingLevel");
            have_state_ = true;
        }
        else
        {
            const auto &entries = child(data, "models");
            for (auto &entry : entries.is_array() ? entries : Json::array())
            {
                AgentModel model{qualified(entry), string_at(entry, "name"), string_at(entry, "provider"), false};
                if (entry.value("reasoning", false))
                {
                    // A level mapped to null is unsupported; xhigh and max exist only when mapped.
                    const auto &map = child(entry, "thinkingLevelMap");
                    for (auto level : {"off", "minimal", "low", "medium", "high", "xhigh", "max"})
                    {
                        const bool listed = map.is_object() && map.contains(level);
                        const bool extra = std::string_view(level) == "xhigh" || std::string_view(level) == "max";
                        if (listed ? !map[level].is_null() : !extra) model.efforts.push_back(level);
                    }
                }
                models_.push_back(std::move(model));
            }
            have_models_ = true;
        }
        if (have_models_ && have_state_)
        {
            for (auto &model : models_)
                if (model.id == current_model_)
                {
                    model.is_default = true;
                    model.default_effort = current_effort_;
                }
            finished_ = true;
        }
        return {};
    }
    if (agent_streams_json(kind_))
    {
        if (string_at(message, "type") != "control_response") return {};
        const auto &response = child(message, "response");
        if (string_at(response, "request_id") != "models") return {};
        if (string_at(response, "subtype") != "success")
        {
            failed_ = true;
            error_ = string_at(response, "error");
            return {};
        }
        const auto &entries = child(child(response, "response"), "models");
        // CodeBuddy Code lists {id, name, description} and names the current one in currentModelId.
        const auto current = string_at(child(response, "response"), "currentModelId");
        if (!current.empty() || (entries.is_array() && !entries.empty() && !child(entries[0], "value").is_string()))
        {
            for (auto &entry : entries.is_array() ? entries : Json::array())
                models_.push_back({string_at(entry, "id"), string_at(entry, "name"), string_at(entry, "description"),
                                   !current.empty() && string_at(entry, "id") == current});
            finished_ = true;
            return {};
        }
        // Claude Code: "default" is the CLI's own choice; the aliases (opus, sonnet…) follow new releases.
        std::string default_model;
        for (auto &entry : entries.is_array() ? entries : Json::array())
            if (string_at(entry, "value") == "default") default_model = string_at(entry, "resolvedModel");
        auto efforts = [](const Json &entry) {
            std::vector<std::string> list;
            const auto &levels = child(entry, "supportedEffortLevels");
            if (entry.value("supportsEffort", false) && levels.is_array())
                for (auto &level : levels)
                    if (level.is_string()) list.push_back(level.get<std::string>());
            return list;
        };
        bool marked = false;
        for (auto &entry : entries.is_array() ? entries : Json::array())
        {
            auto id = string_at(entry, "value");
            if (id.empty() || id == "default") continue;
            bool is_default = !marked && !default_model.empty() && string_at(entry, "resolvedModel") == default_model;
            marked = marked || is_default;
            models_.push_back({id, string_at(entry, "displayName"), string_at(entry, "description"), is_default, efforts(entry)});
        }
        finished_ = true;
        return {};
    }
    // Codex app-server, JSON-RPC 2.0. Requests from the server get a refusal: this client offers
    // no operations.
    const auto method = string_at(message, "method");
    const bool has_id = message.contains("id") && !message["id"].is_null();
    if (!method.empty())
        return has_id ? Json{{"jsonrpc", "2.0"}, {"id", message["id"]},
                             {"error", {{"code", -32601}, {"message", "dr-reader only lists models"}}}}.dump() + "\n"
                      : std::string();
    if (!has_id || !message["id"].is_number_integer()) return {};
    const auto id = message["id"].get<int>();
    if (message.contains("error") && !message["error"].is_null())
    {
        failed_ = true;
        error_ = string_at(child(message, "error"), "message");
        return {};
    }
    if (id == 1)
        return Json{{"method", "initialized"}, {"params", Json::object()}}.dump() + "\n" +
               request(2, "model/list", R"({"limit":100})");
    if (id != pages_ + 2) return {};
    const auto &result = child(message, "result");
    const auto &data = child(result, "data");
    for (auto &entry : data.is_array() ? data : Json::array())
        if (!entry.value("hidden", false))
        {
            AgentModel model{string_at(entry, "model"), string_at(entry, "displayName"), string_at(entry, "description"),
                             entry.value("isDefault", false)};
            const auto &efforts = child(entry, "supportedReasoningEfforts");
            for (auto &effort : efforts.is_array() ? efforts : Json::array())
                if (auto value = string_at(effort, "reasoningEffort"); !value.empty()) model.efforts.push_back(value);
            model.default_effort = string_at(entry, "defaultReasoningEffort");
            models_.push_back(std::move(model));
        }
    auto cursor = string_at(result, "nextCursor");
    if (cursor.empty() || ++pages_ >= 20)
    {
        finished_ = true;
        return {};
    }
    return request(pages_ + 2, "model/list", Json{{"limit", 100}, {"cursor", cursor}}.dump());
}
void AgentModelProbe::end()
{
    if (kind_ != AgentKind::OpenCode || pending_.empty() || models_.empty()) return;
    // Ordered, so variants keep the CLI's low → max order.
    auto object = nlohmann::ordered_json::parse(pending_, nullptr, false);
    pending_.clear();
    if (object.is_discarded() || !object.is_object()) return;
    auto &model = models_.back();
    if (auto name = object.find("name"); name != object.end() && name->is_string()) model.name = name->get<std::string>();
    if (auto variants = object.find("variants"); variants != object.end() && variants->is_object())
        for (auto &[key, _] : variants->items()) model.efforts.push_back(key);
}
std::vector<AgentModel> AgentModelProbe::models() const
{
    std::vector<AgentModel> result;
    for (auto model : models_)
    {
        if (model.id.empty() || model.id.size() > 128) continue;
        try { validate_agent_model(model.id); }
        catch (const std::exception &) { continue; }
        if (std::any_of(result.begin(), result.end(), [&](auto &known) { return known.id == model.id; })) continue;
        if (model.name.empty()) model.name = model.id;
        std::erase_if(model.efforts, [](const std::string &effort) { return effort.empty() || effort.size() > 32 || !identifier(effort); });
        if (std::find(model.efforts.begin(), model.efforts.end(), model.default_effort) == model.efforts.end()) model.default_effort.clear();
        result.push_back(std::move(model));
    }
    return result;
}
} // namespace dr
