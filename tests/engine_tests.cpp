#include "dr/library.h"
#include "dr/agent.h"
#include "dr/annotations.h"
#include "dr/pdf.h"
#include "dr/sections.h"
#include "dr/settings.h"
#include "dr/splitter.h"
#include "dr/wordcount.h"
#include <algorithm>
#include <chrono>
#include <iostream>
#include <miniz.h>
#include <sqlite3.h>
#include <stdexcept>
namespace
{
void require(bool ok, const char *message)
{
    if (!ok)
        throw std::runtime_error(message);
}
template <class F> void rejects(F fn, const char *message)
{
    bool failed = false;
    try
    {
        fn();
    }
    catch (const std::exception &)
    {
        failed = true;
    }
    require(failed, message);
}
void zip(const dr::fs::path &path, const std::vector<std::pair<std::string, std::string>> &files)
{
    mz_zip_archive z{};
    require(mz_zip_writer_init_file(&z, dr::utf8(path).c_str(), 0) != 0, "zip init");
    for (auto &[name, text] : files)
        require(mz_zip_writer_add_mem(&z, name.c_str(), text.data(), text.size(),
                                      static_cast<mz_uint>(MZ_DEFAULT_COMPRESSION)) != 0,
                "zip add");
    require(mz_zip_writer_finalize_archive(&z) != 0, "zip finish");
    mz_zip_writer_end(&z);
}
// Event lines are trimmed copies of real output from codex-cli 0.167, Claude Code 2.1 and opencode 1.19.
void agent_checks()
{
    using dr::AgentEvent;
    using dr::AgentKind;
    auto texts = [](const std::vector<AgentEvent> &events) {
        std::string text;
        for (auto &event : events)
            if (event.type == AgentEvent::Type::Text) text += event.text;
        return text;
    };
    {
        dr::AgentStream claude(AgentKind::Claude);
        require(claude.line(R"({"type":"system","subtype":"init","tools":[],"mcp_servers":[]})").empty(), "claude init is silent");
        std::string answer;
        answer += texts(claude.line(R"({"type":"stream_event","event":{"type":"content_block_start","index":0,"content_block":{"type":"text","text":""}},"parent_tool_use_id":null})"));
        answer += texts(claude.line(R"({"type":"stream_event","event":{"type":"content_block_delta","index":0,"delta":{"type":"text_delta","text":"书中"}},"parent_tool_use_id":null})"));
        answer += texts(claude.line(R"({"type":"stream_event","event":{"type":"content_block_delta","index":0,"delta":{"type":"thinking_delta","thinking":"x"}},"parent_tool_use_id":null})"));
        answer += texts(claude.line(R"({"type":"stream_event","event":{"type":"content_block_delta","index":0,"delta":{"type":"text_delta","text":"写道"}},"parent_tool_use_id":"tool_1"})"));
        answer += texts(claude.line(R"({"type":"assistant","message":{"content":[{"type":"text","text":"书中"}]}})"));
        auto retry = claude.line(R"({"type":"system","subtype":"api_retry","attempt":2,"max_retries":10})");
        require(retry.size() == 1 && retry[0].type == AgentEvent::Type::Status, "claude retry is progress");
        require(claude.line("not json at all").empty() && !claude.succeeded(), "claude ignores noise");
        claude.line(R"({"type":"result","subtype":"success","is_error":false,"result":"书中"})");
        require(answer == "书中" && claude.succeeded(), "claude streams text deltas only once");
        dr::AgentStream failing(AgentKind::Claude);
        auto failed = failing.line(R"({"type":"result","subtype":"success","is_error":true,"result":"API Error: 503"})");
        require(failing.failed() && failed.at(0).type == AgentEvent::Type::Error && failing.last_error() == "API Error: 503", "claude errors fail");
    }
    // Codex app-server and opencode ACP are conversations: each reply is one JSON-RPC line per request.
    auto requests = [](const std::string &reply) {
        std::vector<dr::Json> lines;
        for (size_t start = 0, end; (end = reply.find('\n', start)) != reply.npos; start = end + 1)
            lines.push_back(dr::Json::parse(reply.substr(start, end - start)));
        return lines;
    };
    {
        dr::AgentStream codex(AgentKind::Codex);
        require(codex.interactive(), "codex runs as a server");
        auto opening = requests(codex.start("问题", "gpt-6.1", "high", "C:/tmp/work"));
        require(opening.size() == 1 && opening[0]["method"] == "initialize" && opening[0]["id"] == 1, "codex initializes first");
        codex.line(R"({"id":1,"result":{"userAgent":"codex"}})");
        auto thread = requests(codex.take_reply());
        require(thread.size() == 2 && thread[0]["method"] == "initialized" && thread[1]["method"] == "thread/start" &&
                    thread[1]["params"]["model"] == "gpt-6.1" && thread[1]["params"]["sandbox"] == "read-only" &&
                    thread[1]["params"]["approvalPolicy"] == "never" && thread[1]["params"]["ephemeral"] == true,
                "codex starts a read-only, ephemeral thread with the chosen model");
        codex.line(R"({"id":2,"result":{"thread":{"id":"thr_1"},"model":"gpt-6.1"}})");
        auto turn = requests(codex.take_reply());
        require(turn.size() == 1 && turn[0]["method"] == "turn/start" && turn[0]["params"]["threadId"] == "thr_1" &&
                    turn[0]["params"]["effort"] == "high" && turn[0]["params"]["input"][0]["text"] == "问题",
                "codex asks the question with the effort");
        codex.line(R"({"id":3,"result":{"turn":{"id":"turn_1","items":[],"status":"inProgress"}}})");
        auto approval = requests((codex.line(R"({"id":0,"method":"item/commandExecution/requestApproval","params":{}})"), codex.take_reply()));
        require(approval.size() == 1 && approval[0]["id"] == 0 && approval[0].contains("error"), "codex server requests are refused");
        auto retry = codex.line(R"({"method":"error","params":{"error":{"message":"Reconnecting… 1/5"},"threadId":"thr_1","turnId":"turn_1","willRetry":true}})");
        require(retry.size() == 1 && retry[0].type == AgentEvent::Type::Status, "codex retries are progress");
        std::string answer;
        answer += texts(codex.line(R"({"method":"item/agentMessage/delta","params":{"delta":"第一","itemId":"msg_1","threadId":"thr_1","turnId":"turn_1"}})"));
        answer += texts(codex.line(R"({"method":"item/agentMessage/delta","params":{"delta":"段","itemId":"msg_1","threadId":"thr_1","turnId":"turn_1"}})"));
        answer += texts(codex.line(R"({"method":"item/completed","params":{"item":{"id":"msg_1","type":"agentMessage","text":"第一段"}}})"));
        answer += texts(codex.line(R"({"method":"item/agentMessage/delta","params":{"delta":"第二段","itemId":"msg_2","threadId":"thr_1","turnId":"turn_1"}})"));
        require(answer == "第一段\n\n第二段" && !codex.finished(), "codex streams deltas; messages become paragraphs");
        codex.line(R"({"method":"turn/completed","params":{"threadId":"thr_1","turn":{"id":"turn_1","items":[],"status":"completed"}}})");
        require(codex.succeeded() && codex.finished(), "codex turn completion succeeds");
        dr::AgentStream failing(AgentKind::Codex);
        failing.start("问题");
        failing.line(R"({"id":1,"result":{}})");
        require(!requests(failing.take_reply())[1]["params"].contains("model"), "codex keeps its default model");
        failing.line(R"({"id":2,"result":{"thread":{"id":"thr_2"}}})");
        require(!requests(failing.take_reply())[0]["params"].contains("effort"), "codex keeps its default effort");
        failing.line(R"({"method":"error","params":{"error":{"message":"The 'x' model is not supported"},"threadId":"thr_2","turnId":"t","willRetry":false}})");
        failing.line(R"({"method":"turn/completed","params":{"threadId":"thr_2","turn":{"id":"t","items":[],"status":"failed","error":null}}})");
        require(failing.failed() && failing.last_error() == "The 'x' model is not supported", "codex turn failure");
        dr::AgentStream rejected(AgentKind::Codex);
        rejected.start("问题", "gpt-6.1");
        rejected.line(R"({"id":1,"error":{"code":-32600,"message":"Not initialized"}})");
        require(rejected.failed() && rejected.last_error() == "Not initialized", "codex request errors fail");
    }
    {
        dr::AgentStream opencode(AgentKind::OpenCode);
        auto opening = requests(opencode.start("问题", "magpie/deepseek/deepseek-flash", "high", "C:/tmp/work"));
        require(opening.size() == 1 && opening[0]["method"] == "initialize" && opening[0]["params"]["protocolVersion"] == 1 &&
                    opening[0]["params"]["clientCapabilities"]["terminal"] == false,
                "opencode initializes ACP without client capabilities");
        opencode.line(R"({"jsonrpc":"2.0","id":1,"result":{"protocolVersion":1,"agentCapabilities":{}}})");
        auto session = requests(opencode.take_reply());
        require(session.size() == 1 && session[0]["method"] == "session/new" && session[0]["params"]["cwd"] == "C:/tmp/work" &&
                    session[0]["params"]["mcpServers"].empty(),
                "opencode opens a session in the working directory");
        opencode.line(R"({"jsonrpc":"2.0","id":2,"result":{"sessionId":"ses_1","configOptions":[]}})");
        auto model = requests(opencode.take_reply());
        require(model.size() == 1 && model[0]["method"] == "session/set_config_option" && model[0]["params"]["configId"] == "model" &&
                    model[0]["params"]["value"] == "magpie/deepseek/deepseek-flash" && model[0]["params"]["sessionId"] == "ses_1",
                "opencode selects the model");
        opencode.line(R"({"jsonrpc":"2.0","id":3,"result":{"configOptions":[]}})");
        auto effort = requests(opencode.take_reply());
        require(effort.size() == 1 && effort[0]["params"]["configId"] == "effort" && effort[0]["params"]["value"] == "high", "opencode selects the effort");
        opencode.line(R"({"jsonrpc":"2.0","id":4,"result":{"configOptions":[]}})");
        auto prompt = requests(opencode.take_reply());
        require(prompt.size() == 1 && prompt[0]["method"] == "session/prompt" && prompt[0]["params"]["prompt"][0]["text"] == "问题",
                "opencode asks the question");
        auto permission = requests((opencode.line(R"({"jsonrpc":"2.0","id":0,"method":"session/request_permission","params":{"sessionId":"ses_1"}})"), opencode.take_reply()));
        require(permission.size() == 1 && permission[0]["result"]["outcome"]["outcome"] == "cancelled", "opencode permissions are declined");
        std::string answer;
        answer += texts(opencode.line(R"({"jsonrpc":"2.0","method":"session/update","params":{"sessionId":"ses_1","update":{"sessionUpdate":"agent_thought_chunk","messageId":"prt_0","content":{"type":"text","text":"想"}}}})"));
        answer += texts(opencode.line(R"({"jsonrpc":"2.0","method":"session/update","params":{"sessionId":"ses_1","update":{"sessionUpdate":"agent_message_chunk","messageId":"msg_1","content":{"type":"text","text":"甲"}}}})"));
        answer += texts(opencode.line(R"({"jsonrpc":"2.0","method":"session/update","params":{"sessionId":"ses_1","update":{"sessionUpdate":"agent_message_chunk","messageId":"msg_1","content":{"type":"text","text":"乙"}}}})"));
        answer += texts(opencode.line(R"({"jsonrpc":"2.0","method":"session/update","params":{"sessionId":"ses_1","update":{"sessionUpdate":"agent_message_chunk","messageId":"msg_2","content":{"type":"text","text":"丙"}}}})"));
        require(answer == "甲乙\n\n丙" && !opencode.finished(), "opencode streams chunks, skips thoughts, and separates messages");
        opencode.line(R"({"jsonrpc":"2.0","id":5,"result":{"stopReason":"end_turn"}})");
        require(opencode.succeeded() && opencode.finished(), "opencode end of turn succeeds");
        dr::AgentStream plain(AgentKind::OpenCode);
        plain.start("问题", "", "", "C:/tmp/work");
        plain.line(R"({"jsonrpc":"2.0","id":1,"result":{}})");
        plain.take_reply();
        plain.line(R"({"jsonrpc":"2.0","id":2,"result":{"sessionId":"ses_2"}})");
        require(requests(plain.take_reply())[0]["method"] == "session/prompt", "opencode keeps its defaults without options");
        dr::AgentStream failing(AgentKind::OpenCode);
        failing.start("问题", "x/y", "", "C:/tmp/work");
        failing.line(R"({"jsonrpc":"2.0","id":1,"result":{}})");
        failing.line(R"({"jsonrpc":"2.0","id":2,"result":{"sessionId":"ses_3"}})");
        failing.line(R"({"jsonrpc":"2.0","id":3,"error":{"code":-32603,"message":"Internal error","data":{"message":"Model not found: x/y"}}})");
        require(failing.failed() && failing.last_error() == "Internal error：Model not found: x/y", "opencode errors explain themselves");
        dr::AgentStream refused(AgentKind::OpenCode);
        refused.start("问题", "", "", "C:/tmp/work");
        refused.line(R"({"jsonrpc":"2.0","id":5,"result":{"stopReason":"refusal"}})");
        require(refused.failed(), "opencode refusals fail");
    }
    // Arguments: tool-free, read-only, prompt on stdin, no cmd.exe metacharacters.
    auto codex = dr::agent_arguments(AgentKind::Codex, "gpt-6.1", "high", std::vector<std::string>{"node_repl", "bad name"});
    require(codex.front() == "app-server" && std::count(codex.begin(), codex.end(), "mcp_servers.node_repl.enabled=false") == 1 &&
                std::none_of(codex.begin(), codex.end(), [](auto &arg) { return arg.find("bad name") != arg.npos; }),
            "codex runs app-server and disables valid MCP names");
    auto effortful = dr::agent_arguments(AgentKind::Claude, "opus", "max");
    auto flag = std::find(effortful.begin(), effortful.end(), "--effort");
    require(flag != effortful.end() && flag + 1 != effortful.end() && flag[1] == "max", "claude effort flag");
    require(dr::agent_arguments(AgentKind::OpenCode, "opencode/beam-free", "xhigh") == std::vector<std::string>{"acp"}, "opencode runs ACP");
    for (auto kind : {AgentKind::Codex, AgentKind::Claude, AgentKind::OpenCode})
    {
        auto plain = dr::agent_arguments(kind, "");
        require(std::none_of(plain.begin(), plain.end(), [](auto &arg) { return arg == "--effort" || arg == "--variant" || arg.starts_with("model_reasoning_effort"); }),
                "no effort keeps the CLI default");
    }
    rejects([] { dr::agent_arguments(AgentKind::Claude, "", "high&calc"); }, "efforts cannot inject commands");
    rejects([] { dr::agent_arguments(AgentKind::Codex, "", "a=b"); }, "efforts cannot set other Codex options");
    auto claude = dr::agent_arguments(AgentKind::Claude, "");
    require(std::find(claude.begin(), claude.end(), "--no-session-persistence") != claude.end() &&
                std::find(claude.begin(), claude.end(), "--model") == claude.end(),
            "claude does not persist sessions and keeps its default model");
    for (auto kind : {AgentKind::Codex, AgentKind::Claude, AgentKind::OpenCode})
        for (auto &arg : dr::agent_arguments(kind, "anthropic/claude-sonnet-5", "high"))
            require(arg.find_first_of("&|<>^%!\"") == arg.npos, "agent arguments are cmd-safe");
    rejects([] { dr::agent_arguments(AgentKind::OpenCode, "x & calc"); }, "model names cannot inject commands");
    // Book search and web access open only the read-only tools asked for.
    {
        auto has = [](const std::vector<std::string> &args, const std::string &value) {
            return std::find(args.begin(), args.end(), value) != args.end();
        };
        auto tools_of = [](const std::vector<std::string> &args) {
            auto at = std::find(args.begin(), args.end(), "--tools");
            return at != args.end() && at + 1 != args.end() ? at[1] : std::string("missing");
        };
        require(tools_of(dr::agent_arguments(AgentKind::Claude, "")) == "" && !has(dr::agent_arguments(AgentKind::Claude, ""), "--allowedTools"),
                "claude has no tools by default");
        auto book = dr::agent_arguments(AgentKind::Claude, "", "", {}, {true, false});
        // File tools are never pre-approved: a bare "Read" allow rule would approve every path.
        require(tools_of(book) == "Read,Grep,Glob" && !has(book, "--allowedTools") && has(book, "--strict-mcp-config"), "claude book tools");
        auto both = dr::agent_arguments(AgentKind::Claude, "", "", {}, {true, true});
        auto allowed = std::find(both.begin(), both.end(), "--allowedTools");
        require(tools_of(both) == "Read,Grep,Glob,WebSearch,WebFetch" && allowed != both.end() && allowed[1] == "WebSearch,WebFetch",
                "claude book and web tools; only the web tools are pre-approved");
        require(tools_of(dr::agent_arguments(AgentKind::Claude, "", "", {}, {false, true})) == "WebSearch,WebFetch", "claude web tools");
        auto closed = dr::agent_arguments(AgentKind::Codex, "");
        require(has(closed, "web_search=disabled") && has(closed, "features.shell_tool=false"), "codex closed by default");
        auto searching = dr::agent_arguments(AgentKind::Codex, "", "", {}, {true, true});
        require(has(searching, "web_search=live") && !has(searching, "features.shell_tool=false") &&
                    !has(searching, "features.unified_exec=false") && !has(searching, "features.code_mode_host=false") &&
                    has(closed, "features.code_mode_host=false") && has(searching, "features.computer_use=false"),
                "codex book search keeps the shell, web access searches live");
        for (auto tools : {dr::AgentTools{}, dr::AgentTools{true, false}, dr::AgentTools{true, true}})
            for (auto kind : {AgentKind::Codex, AgentKind::Claude})
                for (auto &arg : dr::agent_arguments(kind, "", "", {}, tools))
                    require(arg.find_first_of("&|<>^%!\"") == arg.npos, "tool arguments are cmd-safe");
        auto config = [](dr::AgentTools tools) {
            for (auto &[key, value] : dr::agent_environment(AgentKind::OpenCode, tools))
                if (key == "OPENCODE_CONFIG_CONTENT") return dr::Json::parse(value);
            return dr::Json();
        };
        auto none = config({});
        require(none["tools"] == dr::Json{{"*", false}} && none["permission"] == dr::Json{{"*", "deny"}}, "opencode closed by default");
        auto reading = config({true, false});
        require(reading["tools"]["grep"] == true && reading["permission"]["read"] == "allow" && reading["permission"]["*"] == "deny" &&
                    !reading["permission"].contains("webfetch") && !reading["permission"].contains("bash") &&
                    !reading["permission"].contains("external_directory"),
                "opencode book search allows only file reading");
        auto web = config({false, true});
        require(web["permission"]["webfetch"] == "allow" && web["tools"]["websearch"] == true && !web["tools"].contains("read"), "opencode web tools");
        auto env = dr::agent_environment(AgentKind::OpenCode, {false, true});
        require(std::any_of(env.begin(), env.end(), [](auto &pair) { return pair.first == "OPENCODE_ENABLE_EXA"; }), "opencode web search enabled");
    }
    // Tool calls are progress, and the answer after them starts a new paragraph.
    {
        dr::AgentStream claude_tools(AgentKind::Claude);
        std::string answer;
        answer += texts(claude_tools.line(R"({"type":"stream_event","event":{"type":"message_start","message":{}},"parent_tool_use_id":null})"));
        answer += texts(claude_tools.line(R"({"type":"stream_event","event":{"type":"content_block_delta","index":0,"delta":{"type":"text_delta","text":"先查一下。"}},"parent_tool_use_id":null})"));
        auto grep = claude_tools.line(R"({"type":"stream_event","event":{"type":"content_block_start","index":1,"content_block":{"type":"tool_use","id":"t1","name":"Grep","input":{}}},"parent_tool_use_id":null})");
        require(grep.size() == 1 && grep[0].type == AgentEvent::Type::Status && grep[0].text == "正在检索全书…", "claude book search progress");
        auto search = claude_tools.line(R"({"type":"stream_event","event":{"type":"content_block_start","index":0,"content_block":{"type":"tool_use","id":"t2","name":"WebSearch","input":{}}},"parent_tool_use_id":null})");
        require(search.size() == 1 && search[0].text == "正在联网搜索…", "claude web search progress");
        answer += texts(claude_tools.line(R"({"type":"stream_event","event":{"type":"message_start","message":{}},"parent_tool_use_id":null})"));
        answer += texts(claude_tools.line(R"({"type":"stream_event","event":{"type":"content_block_delta","index":0,"delta":{"type":"text_delta","text":"第三章写道"}},"parent_tool_use_id":null})"));
        answer += texts(claude_tools.line(R"({"type":"stream_event","event":{"type":"content_block_delta","index":0,"delta":{"type":"text_delta","text":"……"}},"parent_tool_use_id":null})"));
        require(answer == "先查一下。\n\n第三章写道……", "claude messages around tool calls become paragraphs");
        dr::AgentStream codex_tools(AgentKind::Codex);
        auto command = codex_tools.line(R"({"method":"item/started","params":{"item":{"id":"c1","type":"commandExecution","command":"rg x book"}}})");
        auto web_item = codex_tools.line(R"({"method":"item/started","params":{"item":{"id":"w1","type":"webSearch","query":"x"}}})");
        require(command.size() == 1 && command[0].text == "正在检索全书…" && web_item.size() == 1 && web_item[0].text == "正在联网搜索…" &&
                    codex_tools.line(R"({"method":"item/started","params":{"item":{"id":"m1","type":"agentMessage"}}})").empty(),
                "codex tool progress");
        dr::AgentStream opencode_tools(AgentKind::OpenCode);
        auto read = opencode_tools.line(R"({"jsonrpc":"2.0","method":"session/update","params":{"sessionId":"s","update":{"sessionUpdate":"tool_call","toolCallId":"1","title":"grep","kind":"search","status":"pending"}}})");
        auto fetch = opencode_tools.line(R"({"jsonrpc":"2.0","method":"session/update","params":{"sessionId":"s","update":{"sessionUpdate":"tool_call","toolCallId":"2","title":"webfetch","kind":"fetch","status":"pending"}}})");
        require(read.size() == 1 && read[0].text == "正在检索全书…" && fetch.size() == 1 && fetch[0].text == "正在联网搜索…", "opencode tool progress");
    }
    {
        auto settings = dr::default_settings();
        require(settings["application"]["agentBookSearch"] == false && settings["application"]["agentWebSearch"] == false,
                "book search and web access default off");
        auto on = dr::patch_settings(settings, {{"application", {{"agentBookSearch", true}, {"agentWebSearch", true}}}});
        require(on["application"]["agentBookSearch"] == true && on["application"]["agentWebSearch"] == true, "access switches");
        rejects([&] { dr::patch_settings(settings, {{"application", {{"agentWebSearch", "yes"}}}}); }, "access switches are booleans");
    }
    auto names = dr::codex_mcp_server_names("model = \"x\"\n[mcp_servers.node_repl]\n[mcp_servers.node_repl.env]\n  [mcp_servers.\"quoted-one\"]\n[mcp_servers.bad$name]\n[plugins.\"a@b\"]\n");
    require(names == std::vector<std::string>{"node_repl", "quoted-one"}, "codex MCP server names");
    // Settings accept the agent choice and per-CLI models, and reject unsafe model names.
    auto settings = dr::patch_settings(dr::default_settings(), {{"application", {{"agent", "claude"}, {"agentModels", {{"claude", "opus"}}}}}});
    require(settings["application"]["agent"] == "claude" && settings["application"]["agentModels"]["claude"] == "opus" &&
                settings["application"]["agentModels"]["codex"] == "" && settings["application"]["selectionActions"]["ask"] == true,
            "agent settings");
    // The DR Dict lookup action defaults on and can be turned off from the selection menu settings.
    require(settings["application"]["selectionActions"]["drDict"] == true, "DR Dict selection action defaults on");
    auto without_dr_dict = dr::patch_settings(dr::default_settings(), {{"application", {{"selectionActions", {{"drDict", false}}}}}});
    require(without_dr_dict["application"]["selectionActions"]["drDict"] == false &&
                without_dr_dict["application"]["selectionActions"]["dictionary"] == true,
            "DR Dict selection action toggles alone");
    rejects([] { dr::patch_settings(dr::default_settings(), {{"application", {{"agent", "gemini"}}}}); }, "unknown agent");
    rejects([] { dr::patch_settings(dr::default_settings(), {{"application", {{"agentModels", {{"codex", "a;b"}}}}}}); }, "unsafe model");
    auto effort = dr::patch_settings(dr::default_settings(), {{"application", {{"agentEfforts", {{"codex", "xhigh"}}}}}});
    require(effort["application"]["agentEfforts"]["codex"] == "xhigh" && effort["application"]["agentEfforts"]["claude"] == "", "effort settings");
    rejects([] { dr::patch_settings(dr::default_settings(), {{"application", {{"agentEfforts", {{"claude", "high max"}}}}}}); }, "unsafe effort");

    // Model discovery: no model turn, only the CLIs' own listing protocols.
    {
        dr::AgentModelProbe codex(AgentKind::Codex);
        auto args = codex.arguments({"node_repl"});
        require(args.at(0) == "app-server" && std::count(args.begin(), args.end(), "mcp_servers.node_repl.enabled=false") == 1 &&
                    codex.interactive() && codex.start().find(R"("method":"initialize")") != std::string::npos,
                "codex lists models through app-server");
        require(codex.line(R"({"method":"remoteControl/status/changed","params":{"status":"disabled"}})").empty(), "codex notifications need no reply");
        auto refusal = codex.line(R"({"id":7,"method":"item/tool/requestUserInput","params":{}})");
        require(refusal.find(R"("id":7)") != std::string::npos && refusal.find("-32601") != std::string::npos, "codex server requests are refused");
        auto next = codex.line(R"({"id":1,"result":{"userAgent":"dr-reader/0.167.0","codexHome":"C:\\Users\\x\\.codex"}})");
        require(next.find(R"("method":"initialized")") != std::string::npos && next.find(R"("method":"model/list")") != std::string::npos,
                "codex asks for models once initialized");
        auto page = codex.line(R"({"id":2,"result":{"data":[{"id":"gpt-6.1-sol","model":"gpt-6.1-sol","displayName":"GPT-6.1-Sol","description":"Latest workhorse model.","hidden":false,"supportedReasoningEfforts":[{"reasoningEffort":"low","description":"Fast"},{"reasoningEffort":"high","description":"Deep"},{"reasoningEffort":"bad effort"}],"defaultReasoningEffort":"low","isDefault":true},{"id":"x","model":"internal-x","displayName":"X","hidden":true,"isDefault":false}],"nextCursor":"c2"}})");
        require(page.find(R"("cursor":"c2")") != std::string::npos && page.find(R"("id":3)") != std::string::npos && !codex.finished(),
                "codex follows the next page");
        codex.line(R"({"id":3,"result":{"data":[{"model":"gpt-6-astra","displayName":"GPT-6-Astra","isDefault":false},{"model":"gpt-6.1-sol","displayName":"dup"}],"nextCursor":null}})");
        auto models = codex.models();
        require(codex.finished() && !codex.failed() && models.size() == 2 && models[0].id == "gpt-6.1-sol" && models[0].is_default &&
                    models[0].name == "GPT-6.1-Sol" && models[1].id == "gpt-6-astra" &&
                    models[0].efforts == std::vector<std::string>{"low", "high"} && models[0].default_effort == "low" && models[1].efforts.empty(),
                "codex models: hidden and duplicate entries dropped");
        dr::AgentModelProbe rejected(AgentKind::Codex);
        rejected.line(R"({"id":1,"error":{"code":-32600,"message":"Not logged in"}})");
        require(rejected.failed() && rejected.error() == "Not logged in", "codex discovery error");
    }
    {
        dr::AgentModelProbe claude(AgentKind::Claude);
        auto args = claude.arguments();
        require(std::find(args.begin(), args.end(), "stream-json") != args.end() && std::find(args.begin(), args.end(), "--no-session-persistence") != args.end() &&
                    claude.start().find(R"("subtype":"initialize")") != std::string::npos,
                "claude lists models through the initialize control request");
        claude.line(R"({"type":"system","subtype":"init"})");
        require(!claude.finished(), "claude waits for its control response");
        claude.line(R"j({"type":"control_response","response":{"subtype":"success","request_id":"models","response":{"commands":[],"models":[{"value":"default","resolvedModel":"claude-opus-5-5","displayName":"Default (recommended)"},{"value":"opus","resolvedModel":"claude-opus-5-5","displayName":"Opus 5.5","description":"Custom Opus model","supportsEffort":true,"supportedEffortLevels":["low","medium","high","xhigh","max"]},{"value":"sonnet","resolvedModel":"claude-sonnet-5-5","displayName":"Sonnet 5.5"},{"value":"opus[1m]","resolvedModel":"claude-opus-5-5[1m]","displayName":"Opus (1M context)"},{"value":"bad model","displayName":"Bad"}]}}})j");
        auto models = claude.models();
        require(claude.finished() && models.size() == 3 && models[0].id == "opus" && models[0].is_default && !models[1].is_default &&
                    models[2].id == "opus[1m]" && models[0].efforts.size() == 5 && models[0].efforts.back() == "max" && models[1].efforts.empty(),
                "claude models: aliases kept, default marked, unsafe ids dropped");
        dr::AgentModelProbe rejected(AgentKind::Claude);
        rejected.line(R"({"type":"control_response","response":{"subtype":"error","request_id":"models","error":"Invalid API key"}})");
        require(rejected.failed() && rejected.error() == "Invalid API key", "claude discovery error");
    }
    {
        dr::AgentModelProbe opencode(AgentKind::OpenCode);
        require(opencode.arguments() == std::vector<std::string>{"models", "--verbose"} && !opencode.interactive() && opencode.start().empty(),
                "opencode lists models with `opencode models --verbose`");
        // Verbose output: the id line, then the model object; variants are its reasoning efforts.
        for (auto line : {"opencode/beam-free\r", "{", "  \"name\": \"Beam Free\",", "  \"limit\": {", "    \"context\": 1048576", "  },",
                          "  \"variants\": {", "    \"low\": { \"reasoningEffort\": \"low\" },", "    \"xhigh\": {}, \"max\": {}", "  }", "}\r",
                          "magpie/auto/gpt-5.6-luna", "{", "  \"name\": \"GPT-5.6 Luna\",", "  \"variants\": {}", "}",
                          "", "Warning: something", "opencode/beam-free", "plain/model-without-details"})
            opencode.line(line);
        opencode.end();
        auto models = opencode.models();
        require(models.size() == 3 && models[0].id == "opencode/beam-free" && models[0].name == "Beam Free" &&
                    models[0].efforts == std::vector<std::string>{"low", "xhigh", "max"} && models[1].name == "GPT-5.6 Luna" &&
                    models[1].efforts.empty() && models[2].name == "plain/model-without-details",
                "opencode models: names and variants in the CLI's order");
    }
    // 豆包, WorkBuddy (CodeBuddy Code) and a custom stream-json CLI.
    {
        auto has = [](const std::vector<std::string> &args, const std::string &value) {
            return std::find(args.begin(), args.end(), value) != args.end();
        };
        for (auto id : {"doubao", "workbuddy", "custom"})
            require(dr::agent_kind(id) && std::string(dr::agent_id(*dr::agent_kind(id))) == id, "new agent ids round-trip");
        require(!dr::agent_kind("codebuddy") && dr::agent_executables(AgentKind::WorkBuddy).front() == "codebuddy" &&
                    dr::agent_executables(AgentKind::Custom).empty() && dr::agent_executables(AgentKind::Doubao) == std::vector<std::string_view>{"doubao"},
                "executables: WorkBuddy runs codebuddy, the custom CLI has no name to search for");

        auto doubao = dr::agent_arguments(AgentKind::Doubao, "doubao-seed", "high");
        require(doubao == std::vector<std::string>{"acp", "serve", "--permission-mode", "plan", "--model", "doubao-seed", "--effort", "high"},
                "doubao runs its ACP server in plan mode with model and effort as options");
        require(dr::agent_arguments(AgentKind::Doubao, "") == std::vector<std::string>{"acp", "serve", "--permission-mode", "plan"},
                "doubao keeps its defaults");
        auto buddy = dr::agent_arguments(AgentKind::WorkBuddy, "hy4std", "high", {}, {true, true});
        require(has(buddy, "-p") && has(buddy, "stream-json") && has(buddy, "--no-session-persistence") && has(buddy, "--strict-mcp-config") &&
                    has(buddy, "Read,Grep,Glob,WebSearch,WebFetch") && has(buddy, "hy4std") && !has(buddy, "--effort") &&
                    !has(buddy, "--disable-slash-commands"),
                "workbuddy uses the stream-json flags CodeBuddy Code accepts");
        require(has(dr::agent_arguments(AgentKind::Claude, ""), "--disable-slash-commands"), "claude still disables slash commands");
        auto custom = dr::agent_arguments(AgentKind::Custom, "m", "low");
        require(has(custom, "--effort") && !has(custom, "--disable-slash-commands"), "custom CLI gets the common flags");
        for (auto kind : {AgentKind::Doubao, AgentKind::WorkBuddy, AgentKind::Custom})
            for (auto &arg : dr::agent_arguments(kind, "anthropic/claude-sonnet-5", "high", {}, {true, true}))
                require(arg.find_first_of("&|<>^%!\"") == arg.npos, "new agent arguments are cmd-safe");
        auto env = dr::agent_environment(AgentKind::WorkBuddy);
        for (auto key : {"CODEBUDDY_DISABLE_AUTO_MEMORY", "CODEBUDDY_DISABLE_PARENT_MEMORY", "CODEBUDDY_SKIP_GIT_BASH_CHECK"})
            require(std::any_of(env.begin(), env.end(), [&](auto &pair) { return pair.first == key && pair.second == "1"; }),
                    "workbuddy memory and Git Bash prompt are off");

        // 豆包 over ACP: no session options, permission requests declined.
        dr::AgentStream acp(AgentKind::Doubao);
        require(acp.interactive() && requests(acp.start("问题", "doubao-seed", "high", "C:/tmp/work"))[0]["method"] == "initialize",
                "doubao initializes ACP");
        acp.line(R"({"jsonrpc":"2.0","id":1,"result":{"protocolVersion":1}})");
        require(requests(acp.take_reply())[0]["method"] == "session/new", "doubao opens a session");
        acp.line(R"({"jsonrpc":"2.0","id":2,"result":{"sessionId":"s1"}})");
        auto prompt = requests(acp.take_reply());
        require(prompt.size() == 1 && prompt[0]["method"] == "session/prompt" && prompt[0]["id"] == 5,
                "doubao asks right away: model and effort were command-line options");
        auto permission = requests((acp.line(R"({"jsonrpc":"2.0","id":9,"method":"session/request_permission","params":{}})"), acp.take_reply()));
        require(permission[0]["result"]["outcome"]["outcome"] == "cancelled", "doubao permissions are declined");
        auto answer = texts(acp.line(R"({"jsonrpc":"2.0","method":"session/update","params":{"sessionId":"s1","update":{"sessionUpdate":"agent_message_chunk","messageId":"m","content":{"type":"text","text":"答"}}}})"));
        acp.line(R"({"jsonrpc":"2.0","id":5,"result":{"stopReason":"end_turn"}})");
        require(answer == "答" && acp.succeeded(), "doubao streams and completes");
        dr::AgentStream lost(AgentKind::Doubao);
        lost.start("问题", "", "", "C:/tmp/work");
        lost.line(R"({"jsonrpc":"2.0","id":2,"result":{}})");
        require(lost.failed() && lost.last_error() == "豆包 没有创建会话", "doubao failures name the CLI");

        // WorkBuddy answers like Claude Code.
        dr::AgentStream stream(AgentKind::WorkBuddy);
        require(!stream.interactive() && stream.start("问题") == "问题", "workbuddy reads the prompt from stdin");
        auto text = texts(stream.line(R"({"type":"stream_event","event":{"type":"content_block_delta","index":0,"delta":{"type":"text_delta","text":"好"}},"parent_tool_use_id":null})"));
        stream.line(R"({"type":"result","subtype":"success","is_error":false,"result":"好"})");
        require(text == "好" && stream.succeeded(), "workbuddy stream-json answer");

        // Model lists.
        dr::AgentModelProbe doubao_models(AgentKind::Doubao);
        require(doubao_models.arguments() == std::vector<std::string>{"model", "list", "--json"} && !doubao_models.interactive() &&
                    doubao_models.start().empty(),
                "doubao lists models with `doubao model list --json`");
        for (auto line : {"{\"type\":\"result\",\"is_error\":false,", "\"result\":{\"models\":[{\"id\":\"seed\",\"name\":\"Seed\",\"is_default\":true,",
                          "\"efforts\":[\"low\",\"high\"],\"default_effort\":\"low\"},{\"id\":\"bad id\",\"name\":\"x\"}]}}"})
            doubao_models.line(line);
        auto listed = doubao_models.models();
        require(doubao_models.finished() && listed.size() == 1 && listed[0].id == "seed" && listed[0].is_default &&
                    listed[0].efforts == std::vector<std::string>{"low", "high"} && listed[0].default_effort == "low",
                "doubao models, also when the JSON spans lines");
        dr::AgentModelProbe doubao_error(AgentKind::Doubao);
        doubao_error.line(R"({"type":"result","is_error":true,"result":"未登录"})");
        require(doubao_error.failed() && doubao_error.error() == "未登录", "doubao discovery error");
        dr::AgentModelProbe buddy_models(AgentKind::WorkBuddy);
        auto probe_args = buddy_models.arguments();
        require(buddy_models.interactive() && has(probe_args, "--no-session-persistence") && !has(probe_args, "--disable-slash-commands"),
                "workbuddy lists models through the initialize control request");
        buddy_models.line(R"({"type":"control_response","response":{"subtype":"success","request_id":"models","response":{"models":[{"id":"hy4std","name":"Hy4"},{"id":"glm-5","name":"GLM-5","description":"x"}],"currentModelId":"glm-5"}}})");
        auto buddy_list = buddy_models.models();
        require(buddy_models.finished() && buddy_list.size() == 2 && !buddy_list[0].is_default && buddy_list[1].is_default &&
                    buddy_list[1].description == "x",
                "workbuddy models: id/name entries, the current one is the default");
        dr::AgentModelProbe custom_models(AgentKind::Custom);
        custom_models.line(R"({"type":"control_response","response":{"subtype":"success","request_id":"models","response":{"models":[{"value":"default","resolvedModel":"m1"},{"value":"m1","resolvedModel":"m1","displayName":"M1"}]}}})");
        require(custom_models.models().size() == 1 && custom_models.models()[0].is_default, "custom CLI may list models the Claude Code way");

        // Paths the user configures.
        dr::validate_agent_path({});
        dr::validate_agent_path(L"C:\\Tools\\doubao.exe");
        dr::validate_agent_path(L"D:\\npm\\codebuddy.CMD");
        rejects([] { dr::validate_agent_path(L"doubao.exe"); }, "relative CLI path");
        rejects([] { dr::validate_agent_path(L"C:\\Tools\\script.ps1"); }, "CLI path must be exe/cmd/bat");
        auto paths = dr::patch_settings(dr::default_settings(),
                                        {{"application", {{"agent", "custom"}, {"agentPaths", {{"custom", "C:/工具/agent.exe"}, {"doubao", ""}}}}}});
        auto reloaded = dr::parse_settings_toml(dr::format_settings_toml(paths));
        require(reloaded["application"]["agent"] == "custom" && reloaded["application"]["agentPaths"]["custom"] == "C:/工具/agent.exe" &&
                    reloaded["application"]["agentPaths"]["doubao"] == "" && reloaded["application"]["agentModels"]["workbuddy"] == "",
                "CLI paths survive the TOML round trip");
        rejects([] { dr::patch_settings(dr::default_settings(), {{"application", {{"agentPaths", {{"custom", "agent.exe"}}}}}}); }, "relative path setting");
        rejects([] { dr::patch_settings(dr::default_settings(), {{"application", {{"agentPaths", {{"custom", 3}}}}}}); }, "path setting is a string");
    }
    // pi: print mode with its JSON event stream; models through its RPC mode. The event lines are
    // shortened from real `pi -p --mode json` runs of pi 1.9.1.
    {
        auto has = [](const std::vector<std::string> &args, const std::string &value) {
            return std::find(args.begin(), args.end(), value) != args.end();
        };
        require(dr::agent_kind("pi") == AgentKind::Pi && std::string(dr::agent_id(AgentKind::Pi)) == "pi" &&
                    dr::agent_executables(AgentKind::Pi) == std::vector<std::string_view>{"pi"} && !dr::agent_supports_web(AgentKind::Pi) &&
                    dr::agent_supports_web(AgentKind::Claude),
                "pi id, executable and missing web tools");
        auto plain = dr::agent_arguments(AgentKind::Pi, "", "");
        for (auto isolation : {"-p", "--no-session", "--no-extensions", "--no-mcp", "--no-skills", "--no-context-files", "--no-approve", "--no-tools"})
            require(has(plain, isolation), "pi runs isolated, without tools unless asked");
        require(!has(plain, "--model") && !has(plain, "--thinking") && !has(plain, "--tools"), "pi keeps its default model and level");
        auto book = dr::agent_arguments(AgentKind::Pi, "local-llama/qwen4-35b-a3b", "low", {}, {true, true});
        require(has(book, "read,grep,find,ls") && !has(book, "--no-tools") && has(book, "local-llama/qwen4-35b-a3b") && has(book, "--thinking") &&
                    has(book, "low") && !has(book, "bash"),
                "pi book search opens only the read-only tools");
        for (auto &arg : book) require(arg.find_first_of("&|<>^%!\" ") == arg.npos, "pi arguments are cmd-safe");

        dr::AgentStream stream(AgentKind::Pi);
        require(!stream.interactive() && stream.start("问题") == "问题", "pi reads the prompt from stdin");
        stream.line(R"({"type":"session","version":3,"id":"x","cwd":"C:\\tmp"})");
        stream.line(R"({"type":"message_start","message":{"role":"user","content":[{"type":"text","text":"问题"}]}})");
        stream.line(R"({"type":"message_start","message":{"role":"assistant","content":[],"stopReason":"pending"}})");
        auto thinking = stream.line(R"({"type":"message_update","assistantMessageEvent":{"type":"thinking_delta","contentIndex":0,"delta":"想"}})");
        auto status = stream.line(R"({"type":"tool_execution_start","toolCallId":"c","toolName":"read","args":{"path":"book.txt"}})");
        stream.line(R"({"type":"message_end","message":{"role":"assistant","content":[],"stopReason":"toolUse"}})");
        stream.line(R"({"type":"message_start","message":{"role":"assistant","content":[],"stopReason":"pending"}})");
        auto text = texts(stream.line(R"({"type":"message_update","assistantMessageEvent":{"type":"text_delta","contentIndex":1,"delta":"银杏"}})"));
        require(thinking.empty() && status.size() == 1 && status[0].type == dr::AgentEvent::Type::Status && text == "银杏" && !stream.finished(),
                "pi: thinking stays hidden, tool calls are progress, text streams");
        stream.line(R"({"type":"message_end","message":{"role":"assistant","content":[{"type":"text","text":"银杏"}],"stopReason":"stop"}})");
        stream.line(R"({"type":"agent_end","messages":[],"willRetry":false})");
        require(!stream.finished(), "pi: agent_end alone does not settle the run");
        stream.line(R"({"type":"agent_settled","aborted":false})");
        require(stream.succeeded() && stream.answer() == "银杏", "pi answer completes at agent_settled");

        // pi exits 0 when the model call fails: the stop reason decides.
        dr::AgentStream failed(AgentKind::Pi);
        failed.start("问题");
        failed.line(R"({"type":"message_start","message":{"role":"assistant","content":[],"stopReason":"error","errorMessage":"401 Invalid bearer token"}})");
        failed.line(R"({"type":"message_end","message":{"role":"assistant","content":[],"stopReason":"error","errorMessage":"401 Invalid bearer token"}})");
        auto retry = failed.line(R"({"type":"auto_retry_start","attempt":1,"maxAttempts":3,"delayMs":2000,"errorMessage":"529"})");
        failed.line(R"({"type":"agent_settled","aborted":false})");
        require(retry.size() == 1 && retry[0].type == dr::AgentEvent::Type::Status && failed.failed() &&
                    failed.last_error() == "401 Invalid bearer token",
                "pi model errors fail the run with pi's message");
        dr::AgentStream silent(AgentKind::Pi);
        silent.start("问题");
        silent.line(R"({"type":"agent_settled","aborted":false})");
        require(silent.failed() && silent.last_error() == "pi 没有完成回答", "pi without an answer fails");

        // Models: "provider/id", thinking levels from thinkingLevelMap, the current model is the default.
        dr::AgentModelProbe probe(AgentKind::Pi);
        auto probe_args = probe.arguments();
        require(probe.interactive() && has(probe_args, "rpc") && has(probe_args, "--no-tools") && has(probe_args, "--no-extensions"),
                "pi lists models in RPC mode");
        auto opening = requests(probe.start());
        require(opening.size() == 2 && opening[0]["type"] == "get_available_models" && opening[1]["type"] == "get_state", "pi model requests");
        probe.line(R"({"id":"models","type":"response","command":"get_available_models","success":true,"data":{"models":[)"
                   R"({"id":"claude-opus-5-5","name":"Claude Opus 5.5","provider":"anthropic","reasoning":true,"thinkingLevelMap":{"minimal":null,"low":"low","medium":"medium","high":"high","xhigh":"xhigh","max":"max","off":null}},)"
                   R"({"id":"claude-opus-4-6","name":"Claude Opus 4.6","provider":"anthropic","reasoning":true,"thinkingLevelMap":{"max":"max"}},)"
                   R"({"id":"qwen4-35b-a3b","name":"qwen4","provider":"local-llama","reasoning":true},)"
                   R"({"id":"gpt-plain","name":"Plain","provider":"openai","reasoning":false}]}})");
        require(!probe.finished(), "pi waits for get_state too");
        probe.line(R"({"id":"state","type":"response","command":"get_state","success":true,"data":{"model":{"id":"claude-opus-5-5","provider":"anthropic"},"thinkingLevel":"medium"}})");
        auto models = probe.models();
        require(probe.finished() && models.size() == 4 && models[0].id == "anthropic/claude-opus-5-5" && models[0].is_default &&
                    models[0].default_effort == "medium" &&
                    models[0].efforts == std::vector<std::string>{"low", "medium", "high", "xhigh", "max"} &&
                    models[1].efforts == std::vector<std::string>{"off", "minimal", "low", "medium", "high", "max"} &&
                    models[2].id == "local-llama/qwen4-35b-a3b" && !models[2].is_default &&
                    models[2].efforts == std::vector<std::string>{"off", "minimal", "low", "medium", "high"} && models[3].efforts.empty(),
                "pi models and thinking levels");
        dr::AgentModelProbe refused(AgentKind::Pi);
        refused.line(R"({"id":"models","type":"response","command":"get_available_models","success":false,"error":"no auth"})");
        require(refused.failed() && refused.error() == "no auth", "pi model list error");

        auto pi_settings = dr::patch_settings(dr::default_settings(),
                                              {{"application", {{"agent", "pi"}, {"agentModels", {{"pi", "local-llama/qwen4-35b-a3b"}}}, {"agentEfforts", {{"pi", "low"}}}}}});
        auto reloaded = dr::parse_settings_toml(dr::format_settings_toml(pi_settings));
        require(reloaded["application"]["agent"] == "pi" && reloaded["application"]["agentModels"]["pi"] == "local-llama/qwen4-35b-a3b" &&
                    reloaded["application"]["agentEfforts"]["pi"] == "low" && reloaded["application"]["agentPaths"]["pi"] == "",
                "pi settings survive the TOML round trip");
    }
}
} // namespace
int main()
{
    auto root =
        dr::fs::temp_directory_path() /
        ("dr-reader-tests-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    try
    {
        dr::fs::create_directories(root);
        require(dr::resolve_href("OPS/Text/a.xhtml", "../Images/a%20b.png") == "OPS/Images/a b.png",
                "relative URI");
        rejects([] { dr::resolve_href("a.xhtml", "../escape"); }, "traversal rejected");
        rejects([] { dr::resolve_href("", "%2e%2e/out"); }, "encoded traversal rejected");
        {
            const std::string input = "&amp;&lt;&gt;&quot;&apos;&#160;&#xA0;&nbsp;&copy;&NotEqualTilde;&unknown;";
            const std::string expected = "&amp;&lt;&gt;&quot;&apos;&#160;&#xA0;&#xA0;&#xA9;&#x2242;&#x338;&unknown;";
            require(dr::xml_compatible_entities(input) == expected, "HTML5 named entities become XML-safe numeric references");
            require(dr::xml_compatible_entities(expected) == expected, "entity normalization is idempotent");
            const std::string raw = R"(<!DOCTYPE html [<!ENTITY example "&nbsp;">]><!-- &copy; --><![CDATA[&nbsp;]]><?test &copy;?>)";
            require(dr::xml_compatible_entities(raw) == raw, "entities in declarations, comments and CDATA remain literal");
            auto entities = dr::split_xhtml("entities.xhtml",
                R"entity(<html><head/><body><h1 id="heading">目&nbsp;&nbsp;录</h1><p title="A&nbsp;B">正文&nbsp;&copy;&NotEqualTilde; &amp;nbsp; &lt;tag&gt;</p><a href="javascript&colon;alert(1)">链接</a></body></html>)entity");
            require(entities.flows[0].title == "目  录\n" && entities.flows[0].text.find("正文 ©≂̸ &nbsp; <tag>") != std::string::npos,
                    "split chapter title and search text contain decoded Unicode, without double decoding literal entities");
            pugi::xml_document parsed;
            require(parsed.load_string(entities.flows[0].html.c_str()), "entity-normalized output remains valid XML");
            const auto paragraph = dr::child_named(dr::child_named(parsed.document_element(), "body"), "p");
            require(std::string(paragraph.attribute("title").value()) == "A B", "attribute entities decode before parsing");
            require(entities.flows[0].html.find("&amp;copy;") == std::string::npos &&
                        entities.flows[0].html.find("javascript") == std::string::npos,
                    "entity output is not double escaped and sanitization sees decoded URL schemes");
        }
        {
            const auto mixed = dr::count_words("你好，世界。Hello, world! don't “well-known” 3.14 1,000 ＡＢＣ 😀 々");
            require(mixed.cjk == 5 && mixed.words == 7 && mixed.punctuation == 7,
                    "Han characters count singly, words by run, punctuation and symbols separately");
            require(dr::count_words("end-  -- 'quote'").words == 2 && dr::count_words("end-  -- 'quote'").punctuation == 5,
                    "joiners only bind letters on both sides");
            pugi::xml_document doc;
            doc.load_string(R"(<html><head><title>标题</title></head><body><p><span>T</span>he <ruby>汉<rp>(</rp><rt>hàn</rt><rp>)</rp></ruby>字</p><p>next</p><script>x</script></body></html>)");
            const auto text = dr::reading_text(doc);
            const auto counted = dr::count_words(text);
            require(counted.words == 2 && counted.cjk == 2 && counted.punctuation == 0,
                    "reading text keeps inline markup contiguous and skips ruby annotations, head and scripts");
            {
                // calibre's get_length: per-block lines of 70 characters (h1: 30, plus 2 margin
                // lines), media as text, a nested block's tail with that block, at least a page.
                pugi::xml_document cover;
                cover.load_string("<html><body><p>封面</p></body></html>");
                require(dr::reading_length(cover) == dr::reading_chars_per_page, "a short file weighs one page");
                pugi::xml_document chapter;
                const auto markup = "<html><head><title>标题标题</title></head><body><h1>标题</h1><p>" + std::string(7000, 'x') +
                    "</p><p>x<img src=\"a.png\"/></p><div><p>yy</p>" + std::string(70, 'y') +
                    "</div><svg:svg xmlns:svg=\"http://www.w3.org/2000/svg\"><svg:rect/></svg:svg><script>zzz</script></body></html>";
                chapter.load_string(markup.c_str());
                // h1 1+2, text 100, x+img 1001 -> 15, yy+tail 72 -> 2, svg 1000 -> 15 lines.
                require(dr::reading_length(chapter) == 135 * 70,
                        ("reading length follows calibre's line estimate: " + std::to_string(dr::reading_length(chapter))).c_str());
            }
            const auto opf = root / "opf-metadata";
            dr::write_file(opf / "META-INF" / "container.xml", R"(<container><rootfiles><rootfile full-path="OEBPS/content.opf"/></rootfiles></container>)");
            dr::write_file(opf / "OEBPS" / "content.opf", R"(<package xmlns="http://www.idpf.org/2007/opf" xmlns:dc="http://purl.org/dc/elements/1.1/" xmlns:opf="http://www.idpf.org/2007/opf"><metadata>
<dc:title id="t1">  三体  </dc:title><dc:title id="t2">地球往事</dc:title><meta refines="#t2" property="title-type">subtitle</meta>
<dc:creator id="c2">刘慈欣</dc:creator><meta refines="#c2" property="role" scheme="marc:relators">aut</meta><meta refines="#c2" property="display-seq">1</meta>
<dc:creator id="c3">Ken Liu</dc:creator><meta refines="#c3" property="role" scheme="marc:relators">trl</meta>
<dc:creator opf:role="aut">第二作者</dc:creator>
<dc:publisher>重庆出版社</dc:publisher><dc:date opf:event="modification">2020-01-01</dc:date><dc:date>2008-01-15T00:00:00Z</dc:date>
<dc:language>zh-CN</dc:language><dc:language>und</dc:language><dc:subject>科幻, 小说</dc:subject><dc:subject>小说</dc:subject>
<dc:identifier opf:scheme="ISBN">978-7-5366-9293-0</dc:identifier><dc:identifier>urn:uuid:1234</dc:identifier><dc:identifier>urn:isbn:9787536692931</dc:identifier>
<dc:description>&lt;p&gt;第一段&amp;nbsp;&amp;amp;&lt;/p&gt;&lt;p&gt;第二段&lt;br/&gt;第三行&lt;/p&gt;</dc:description>
<meta property="belongs-to-collection" id="s">地球往事三部曲</meta><meta refines="#s" property="collection-type">series</meta><meta refines="#s" property="group-position">1</meta>
</metadata><manifest/><spine/></package>)");
            const auto meta = dr::read_opf_metadata(opf);
            require(meta["title"] == "三体" && meta["subtitle"] == "地球往事", "main title and refined subtitle");
            require(meta["authors"] == dr::Json::array({"第二作者", "刘慈欣"}), "only aut roles are authors, ordered by display-seq");
            require(meta["contributors"] == dr::Json::array({{{"name", "Ken Liu"}, {"role", "trl"}}}), "translator kept as contributor");
            require(meta["publisher"] == "重庆出版社" && meta["published"] == "2008-01-15", "publisher and publication date");
            require(meta["languages"] == dr::Json::array({"zh-CN"}) && meta["subjects"] == dr::Json::array({"科幻", "小说"}),
                    "languages skip und, subjects split by comma and deduplicate");
            require(meta["identifiers"] == dr::Json::array({{{"scheme", "isbn"}, {"value", "9787536692930"}}}),
                    "ISBN check digits validated, uuid hidden, invalid ISBN dropped");
            require(meta["description"] == "第一段 &\n第二段\n第三行", "escaped HTML description becomes plain paragraphs");
            require(meta["series"] == "地球往事三部曲" && meta["seriesIndex"] == 1.0, "EPUB 3 series collection");
        }
        std::string source =
            R"(<html xmlns="http://www.w3.org/1999/xhtml"><head><title>test</title><link href="style.css" rel="stylesheet"/></head><body><section id="outer"><h1 id="start">一</h1><p>开头文字<a href="#end">跳转</a></p><div><h2 style="page-break-before: always" id="end">二</h2><p>结尾文字</p></div></section></body></html>)";
        auto result = dr::split_xhtml("OPS/text.xhtml", source);
        require(result.flows.size() == 2, "page break split nested DOM");
        require(result.anchors.at("start") == result.flows[0].path, "first anchor");
        require(result.anchors.at("end") == result.flows[1].path, "second anchor");
        require(result.flows[1].html.find("style.css") != std::string::npos, "head preserved");
        require(result.flows[1].html.find("id=\"outer\"") == std::string::npos,
                "duplicated ancestor anchor removed");
        for (auto &flow : result.flows)
        {
            pugi::xml_document d;
            require(d.load_string(flow.html.c_str()), "valid split XML");
        }
        std::string large = "<html><head/><body><section>";
        for (int i = 0; i < 80; ++i)
            large += "<p id=\"p" + std::to_string(i) + "\">" + std::string(100, 'a') + "</p>";
        large += "</section></body></html>";
        auto sized = dr::split_xhtml("long.xhtml", large, {1024, true});
        require(sized.flows.size() > 2, "size split");
        require(sized.anchors.size() == 81, "all anchors preserved");
        auto css_split = dr::split_xhtml(
            "css.xhtml",
            R"(<html><head><style>.part {break-before: page}</style></head><body><p>前文</p><section class="part"><p>后文</p></section></body></html>)");
        require(css_split.flows.size() == 2, "embedded CSS class page break");
        auto linked_css = dr::split_xhtml(
            "linked.xhtml", R"(<html><head/><body><p>前文</p><p class="part">后文</p></body></html>)",
            {1024, true, "body p.part {page-break-before: always}"});
        require(linked_css.flows.size() == 2, "linked CSS descendant selector");
        auto unicode = dr::split_xhtml("OPS/中文.xhtml", source);
        require(unicode.flows[1].path == "OPS/中文.dr-1.xhtml", "Unicode split filenames");
        auto dangerous = dr::split_xhtml(
            "safe.xhtml",
            "<html><head/><body><script>alert(1)</script><p onclick=\"evil()\">安全内容</p></body></html>");
        require(dangerous.flows[0].html.find("<script>") == std::string::npos, "script removed");
        require(dangerous.flows[0].html.find("onclick") == std::string::npos, "event removed");
        auto epub = root / "fixture.epub";
        zip(epub,
            {{"mimetype", "application/epub+zip"},
             {"META-INF/container.xml",
              R"(<container><rootfiles><rootfile full-path="OPS/package.opf"/></rootfiles></container>)"},
             {"OPS/package.opf",
              R"(<package xmlns:dc="urn:dc"><metadata><dc:title>测试书</dc:title><dc:creator>测试作者</dc:creator></metadata><manifest><item id="c" href="text.xhtml" media-type="application/xhtml+xml"/><item id="nav" href="nav.xhtml" properties="nav" media-type="application/xhtml+xml"/></manifest><spine><itemref idref="c"/></spine></package>)"},
             {"OPS/text.xhtml", source},
             {"OPS/nav.xhtml",
              R"(<html xmlns:epub="urn:epub"><body><nav epub:type="toc"><ol><li><a href="text.xhtml#start">第一节</a></li><li><a href="text.xhtml#end">第二节</a></li></ol></nav></body></html>)"}});
        {
            const auto ncx_fixture = root / "ncx-labels.epub";
            const std::string package = R"(<package><metadata><title>NCX labels</title></metadata><manifest><item id="c" href="text.xhtml" media-type="application/xhtml+xml"/><item id="toc" href="toc.ncx" media-type="application/x-dtbncx+xml"/></manifest><spine toc="toc"><itemref idref="c"/></spine></package>)";
            const auto fixture = [&](const std::string &ncx) {
                zip(ncx_fixture, {{"META-INF/container.xml", R"(<container><rootfiles><rootfile full-path="OPS/package.opf"/></rootfiles></container>)"},
                    {"OPS/package.opf", package}, {"OPS/text.xhtml", source}, {"OPS/toc.ncx", ncx}});
            };
            std::string ncx = R"(<ncx xmlns:n="urn:ncx"><navMap><navPoint><navLabel><text>第一章&lt;原文&gt;<@>标题 &amp; 名称 <![CDATA[<@>]]></text></navLabel><content src="text.xhtml#start"/><navPoint><navLabel><n:text>)";
            ncx += static_cast<char>(0xc7);
            ncx += R"(第二节 < 5</n:text></navLabel><content src="text.xhtml#end"/></navPoint></navPoint></navMap></ncx>)";
            fixture(ncx);
            auto recovered = dr::import_epub(ncx_fixture, root / "ncx-recovered");
            require(recovered["toc"].size() == 2 && recovered["toc"][0]["title"] == "第一章<原文> 标题 & 名称",
                    "NCX recovers invalid angle markers as separators without double escaping entities or CDATA");
            require(dr::clean_toc_title("第1章<@>无法无动于衷") == "第1章 无法无动于衷" &&
                        dr::clean_toc_title(" A <#> B<*-+>C ") == "A B C",
                    "symbol-only bracket markers become one separating space");
            require(dr::clean_toc_title("第<5>章 <原文> < 5 <@@@@> <> a<b") == "第<5>章 <原文> < 5 <@@@@> <> a<b",
                    "digits, names, spaced or long brackets stay literal");
            require(recovered["toc"][1]["title"] == "�第二节 < 5" && recovered["toc"][1]["depth"] == 1 &&
                        recovered["toc"][1]["href"].get<std::string>().find(".dr-1.xhtml#end") != std::string::npos,
                    "NCX repairs invalid UTF-8 in prefixed labels, preserving hierarchy and remapped links");
            require(!recovered.dump().empty(), "repaired NCX metadata is valid UTF-8 JSON");
            fixture("<ncx><navMap><navPoint><navLabel><text>标题</text></navLabel></navMap></ncx>");
            try
            {
                dr::import_epub(ncx_fixture, root / "ncx-malformed");
                throw std::runtime_error("malformed NCX structure was accepted");
            }
            catch (const std::exception &error)
            {
                require(std::string(error.what()).find("第 1 行") != std::string::npos,
                        "broken NCX structure stays an error and reports its location");
            }
        }
        std::string id;
        std::string annotation_href;
        {
        dr::Library library(root / "library");
        auto book = library.import_book(epub);
        id = book["id"].get<std::string>();
        require(book["title"] == "测试书", "metadata");
        require(book["chapters"].size() == 2, "spine split");
        require(book["toc"][1]["href"].get<std::string>().find(".dr-1.xhtml#end") != std::string::npos,
                "TOC remap");
        annotation_href = book["chapters"][1]["href"].get<std::string>();
        auto html = dr::read_file(root / "library" / "books" / id / "content" / "OPS" / "text.dr-0.xhtml");
        require(html.find("text.dr-1.xhtml#end") != std::string::npos, "cross-flow link remap");
        require(library.import_book(epub)["id"] == id && library.list().size() == 1, "duplicate import");
        const dr::Json private_shelf = {{"id", "private"}, {"name", "隐私书架"}, {"bookIds", dr::Json::array()}};
        require(library.shelves() == dr::Json::array({private_shelf}), "new library has only the private shelf");
        const auto literature = dr::Json::array({{{"id", "test-shelf"}, {"name", "文学"}, {"bookIds", dr::Json::array({id})}}});
        const auto shelves = dr::Json::array({private_shelf, literature[0]});
        require(library.save_shelves(literature) == shelves, "save shelf membership; the private shelf is kept first");
        rejects([&] { library.save_shelves(dr::Json::array({shelves[1], shelves[1]})); }, "reject duplicate shelves");
        rejects([&] { library.save_shelves(dr::Json::array({{{"id", "x"}, {"name", "隐私书架"}, {"bookIds", dr::Json::array()}}})); },
                "the private shelf name is reserved");
        rejects([&] { library.save_shelves(dr::Json::array({{{"id", "private"}, {"name", "私密"}, {"bookIds", dr::Json::array()}}})); },
                "the private shelf cannot be renamed");
        require(library.shelves() == shelves, "invalid save preserves shelves");
        auto hidden = shelves;
        hidden[0]["bookIds"] = dr::Json::array({id});
        require(library.save_shelves(hidden) == hidden, "hiding a book stores it in the private shelf");
        dr::write_file(root / "legacy-shelves" / "shelves.json",
                       R"([{"id":"a","name":"文学","bookIds":[]},{"id":"old","name":"隐私书架","bookIds":[]}])");
        {
            dr::Library legacy(root / "legacy-shelves");
            const auto adopted = legacy.shelves();
            require(adopted.size() == 2 && adopted[0]["id"] == "private" && adopted[1]["id"] == "a",
                    "an existing shelf with the reserved name becomes the private shelf");
        }
        auto covered_shelves = shelves;
        covered_shelves[1]["cover"] = {{"bookId", id}};
        require(library.save_shelves(covered_shelves) == covered_shelves, "book cover persists");
        covered_shelves[1]["cover"] = {{"image", "data:image/webp;base64,UklGRg=="}};
        require(library.save_shelves(covered_shelves) == covered_shelves, "uploaded cover persists");
        covered_shelves[1]["cover"] = {{"image", "file:///private.png"}};
        rejects([&] { library.save_shelves(covered_shelves); }, "reject invalid cover source");
        library.save_shelves(shelves);
        require(library.save_position(id, {{"chapter", 1}, {"ratio", 1}})["progress"] < 1, "content end precedes completion page");
        require(library.save_position(id, {{"chapter", 2}, {"ratio", 1}})["progress"] == 1, "completion page reaches 100 percent");
        require(dr::Library(root / "library").get(id)["position"]["chapter"] == 2, "completion survives restart");
        rejects([&] { library.save_position(id, {{"chapter", 3}, {"ratio", 0}}); }, "reject position beyond completion");
        {
            // Progress weighs chapters by reading length (calibre's get_length): a cover file
            // weighs a page, not half the book.
            const auto file = root / "library" / "books" / id / "book.json";
            auto stored = dr::Json::parse(dr::read_file(file));
            require(stored["chapters"][0].contains("readingLength") && stored["progressVersion"] == 1,
                    "saving a position measures the chapters");
            stored["chapters"][0]["readingLength"] = 2520;
            stored["chapters"][1]["readingLength"] = 97480;
            dr::write_file(file, stored.dump());
            const double front = library.save_position(id, {{"chapter", 0}, {"ratio", 1}})["progress"];
            const double inside = library.save_position(id, {{"chapter", 1}, {"ratio", 0.5}})["progress"];
            require(std::abs(front - 0.0252) < 1e-9 && std::abs(inside - 0.5126) < 1e-9,
                    ("progress weighted by chapter length: " + std::to_string(front) + ", " + std::to_string(inside)).c_str());
            // A book read before weighting gets its stored percentage recomputed once, in place.
            stored = dr::Json::parse(dr::read_file(file));
            stored.erase("progressVersion");
            stored["progress"] = 0.5;
            stored["position"] = {{"chapter", 0}, {"ratio", 1.0}};
            for (auto &chapter : stored["chapters"]) chapter.erase("readingLength");
            dr::write_file(file, stored.dump());
            const auto migrated = dr::Library(root / "library").get(id);
            const double first = migrated["chapters"][0]["readingLength"], second = migrated["chapters"][1]["readingLength"];
            require(migrated["position"]["chapter"] == 0 && migrated["position"]["ratio"] == 1.0 &&
                        std::abs(migrated["progress"].get<double>() - first / (first + second)) < 1e-9 &&
                        dr::Json::parse(dr::read_file(file))["progressVersion"] == 1,
                    "stored progress is migrated to chapter weights");
        }
        library.save_position(id, {{"chapter", 1}, {"ratio", 0.4}});
        {
            dr::Library reopened(root / "library");
            require(reopened.shelves() == shelves, "shelves survive restart");
            {
                // A book imported before TOC title cleaning keeps its "<@>" marker on disk.
                const auto file = root / "library" / "books" / id / "book.json";
                auto stored = dr::Json::parse(dr::read_file(file));
                stored["toc"][0]["title"] = "第一节<@>旧标题";
                stored.erase("tocTitleVersion");
                dr::write_file(file, stored.dump(2));
                const auto migrated = reopened.get(id);
                const auto saved = dr::Json::parse(dr::read_file(file));
                require(migrated["toc"][0]["title"] == "第一节 旧标题" && saved["toc"][0]["title"] == "第一节 旧标题" &&
                            saved["tocTitleVersion"] == dr::toc_title_version && saved["position"] == stored["position"] &&
                            saved["progress"] == stored["progress"],
                        "old TOC titles are cleaned once in place, keeping reading position");
            }
            require(reopened.get(id)["position"]["chapter"] == 1, "progress survives restart");
            require(reopened.search(id, "结尾").size() == 1, "C++ search");
            {
                // Each match is its own result, located by occurrence and the text before it.
                const auto chapter = reopened.get(id)["chapters"].size() - 1;
                const auto file = root / "library" / "books" / id / "search" / (std::to_string(chapter) + ".txt");
                const auto original = dr::read_file(file);
                dr::write_file(file, "前文 Lamp 一盏灯。\n又一盏 lamp，第三个 LAMP。");
                struct Restore { dr::fs::path file; std::string text; ~Restore() { dr::write_file(file, text); } } restore{file, original};
                const auto found = reopened.search(id, "lamp");
                require(found.size() == 3 && found[0]["chapter"] == chapter && found[2]["occurrence"] == 2 &&
                            found[0]["match"] == "Lamp" && found[1]["before"] == "前文 Lamp 一盏灯。\n又一盏 " &&
                            found[2]["after"] == "。" && found[1]["snippet"] == "前文 Lamp 一盏灯。\n又一盏 lamp，第三个 LAMP。",
                        "search lists every match, ignoring ASCII case, with its context");
            }
            // Chapters are parsed as HTML: <title/> would swallow the document as title text.
            require(dr::html_compatible(R"(<head><title/><link href="a.css"/></head><p a="x/>" b='y'/><svg:path d="M0"/><br/>)") ==
                        R"(<head><title></title><link href="a.css"/></head><p a="x/>" b='y'></p><svg:path d="M0"></svg:path><br/>)",
                    "self-closing non-void elements are written HTML-safe");
            // The fixture's second chapter reads "二结尾文字": five visible characters.
            auto lengths = reopened.chapter_lengths(id);
            require(lengths.size() == reopened.get(id)["chapters"].size() && lengths[1] == 5,
                    "chapter lengths count visible characters without whitespace");
            // Chapters read "一开头文字跳转" and "二结尾文字"; the <title> in head is not text.
            auto info = reopened.info(id);
            require(info["title"] == "测试书" && info["authors"] == dr::Json::array({"测试作者"}) &&
                        info["chapters"] == 2 && info["words"]["cjk"] == 12 &&
                        info["words"]["withPunctuation"] == 12 && info["words"]["withoutPunctuation"] == 12,
                    "book info reads cached OPF metadata and counts every chapter");
            require(reopened.toggle_bookmark(id, {{"chapter", 1}, {"ratio", 0.4}})["bookmarks"].size() == 1,
                    "bookmark add");
            require(reopened.toggle_bookmark(id, {{"chapter", 1}, {"ratio", 0.4}})["bookmarks"].empty(),
                    "bookmark remove");
        }
        std::string annotation_id;
        {
            dr::AnnotationStore annotations(root / "annotations.sqlite3");
            auto annotation = annotations.save(
                id, {{"chapter", 1}, {"href", annotation_href}, {"start", 0}, {"end", 4},
                     {"quote", "结尾文字"}, {"prefix", "前文"}, {"suffix", "后文"}, {"note", "重要"},
                     {"color", "green"}, {"style", "highlight"}});
            annotation_id = annotation["id"].get<std::string>();
            require(!annotation_id.empty(), "annotation insert");
            require(annotations.list(id).size() == 1, "annotation list");
            auto emoji_json = dr::Json::parse(
                std::string(R"({"chapter":1,"href":")") + annotation_href +
                R"(","start":20,"end":22,"quote":"\uD83D\uDE00","prefix":"","suffix":"","note":"emoji","color":"yellow","style":"highlight"})");
            auto emoji = annotations.save(id, emoji_json);
            require(!emoji["id"].get<std::string>().empty(), "UTF-16 annotation offsets");
            annotations.remove(id, emoji["id"]);
            annotation["note"] = "修订后的笔记";
            annotation["color"] = "blue";
            auto revised = annotations.save(id, annotation);
            require(revised["note"] == "修订后的笔记" && revised["color"] == "blue",
                    "annotation update");
        }
        {
            dr::AnnotationStore reopened_annotations(root / "annotations.sqlite3");
            require(reopened_annotations.list(id).size() == 1 &&
                        reopened_annotations.list(id)[0]["note"] == "修订后的笔记",
                    "annotation persistence");
            reopened_annotations.remove(id, annotation_id);
            require(reopened_annotations.list(id).empty(), "annotation delete");
        }
        {
            // A version 1 database only allowed five colour names; opening it must rebuild the
            // table without losing rows, after which custom #rrggbb colours save.
            const auto legacy_path = root / "legacy.sqlite3";
            sqlite3 *legacy = nullptr;
            require(sqlite3_open(legacy_path.string().c_str(), &legacy) == SQLITE_OK, "legacy database");
            const char *v1 = R"(CREATE TABLE annotations(
              id TEXT PRIMARY KEY, book_id TEXT NOT NULL, chapter INTEGER NOT NULL CHECK(chapter>=0), href TEXT NOT NULL,
              start_offset INTEGER NOT NULL CHECK(start_offset>=0), end_offset INTEGER NOT NULL CHECK(end_offset>start_offset),
              quote TEXT NOT NULL CHECK(length(quote)>0), prefix TEXT NOT NULL DEFAULT '', suffix TEXT NOT NULL DEFAULT '',
              note TEXT NOT NULL DEFAULT '', color TEXT NOT NULL CHECK(color IN ('yellow','green','blue','pink','purple')),
              style TEXT NOT NULL CHECK(style IN ('highlight','underline')),
              created_at INTEGER NOT NULL DEFAULT(unixepoch()), updated_at INTEGER NOT NULL DEFAULT(unixepoch()));
              INSERT INTO annotations(id,book_id,chapter,href,start_offset,end_offset,quote,note,color,style)
                VALUES('old','book',0,'c.html',0,2,'旧注','保留','pink','underline');
              PRAGMA user_version=1;)";
            require(sqlite3_exec(legacy, v1, nullptr, nullptr, nullptr) == SQLITE_OK, "legacy schema");
            sqlite3_close(legacy);
            dr::AnnotationStore migrated(legacy_path);
            auto kept = migrated.list("book");
            require(kept.size() == 1 && kept[0]["id"] == "old" && kept[0]["note"] == "保留" &&
                        kept[0]["color"] == "pink" && kept[0]["style"] == "underline",
                    "schema 2 migration keeps every annotation");
            auto custom = migrated.save("book", {{"chapter", 0}, {"href", "c.html"}, {"start", 4}, {"end", 6},
                                                 {"quote", "新色"}, {"color", "#a1b2c3"}, {"style", "highlight"}});
            require(custom["color"] == "#a1b2c3", "custom highlight colour");
            // Removing the mark from an annotation with a note keeps the note (schema 3).
            auto note_only = migrated.save("book", {{"id", "old"}, {"chapter", 0}, {"href", "c.html"}, {"start", 0},
                                                    {"end", 2}, {"quote", "旧注"}, {"note", "保留"}, {"color", "pink"},
                                                    {"style", "note"}});
            require(note_only["style"] == "note" && note_only["note"] == "保留", "note-only annotations save");
            rejects([&] { migrated.save("book", {{"chapter", 0}, {"href", "c.html"}, {"start", 8}, {"end", 9},
                                                 {"quote", "错"}, {"color", "pink"}, {"style", "strike"}}); },
                    "unknown annotation styles are rejected");
            rejects([&] { migrated.save("book", {{"chapter", 0}, {"href", "c.html"}, {"start", 8}, {"end", 9},
                                                 {"quote", "错"}, {"color", "#ABC"}, {"style", "highlight"}}); },
                    "malformed highlight colours are rejected");
        }
        {
            // Reopening a migrated database is a no-op.
            dr::AnnotationStore again(root / "legacy.sqlite3");
            require(again.list("book").size() == 2, "migrated database reopens");
        }
        auto defaults = dr::default_settings();
        require(dr::parse_settings_toml(dr::format_settings_toml(defaults)) == defaults,
                "all default settings round trip through TOML");
        {
            const auto config_root = root / "配置迁移";
            dr::Library migration(config_root);
            auto old_settings = dr::patch_settings(defaults, {
                {"application", {{"librarySort", "author"}, {"theme", "dark"}}},
                {"reading", {{"fontFamily", "中文字体 \"测试\""}, {"fontSize", 26}}},
                {"window", {{"widthRatio", 0.7}, {"heightRatio", 0.8}}}
            });
            dr::write_file(config_root / "settings.json", old_settings.dump(2));
            require(migration.settings() == old_settings && dr::fs::exists(config_root / "config.toml"),
                    "legacy JSON settings migrate to TOML, including Unicode strings and window ratios");
            require(dr::read_file(config_root / "settings.json") == old_settings.dump(2),
                    "migration preserves the original JSON backup");
            dr::write_file(config_root / "settings.json", defaults.dump());
            dr::Library reopened(config_root);
            require(reopened.settings() == old_settings, "TOML takes precedence over legacy JSON");
            auto changed = reopened.save_settings({{"application", {{"librarySort", "read"}, {"dictionaries", dr::Json::array()}}}});
            require(dr::parse_settings_toml(dr::read_file(config_root / "config.toml")) == changed &&
                        changed["application"]["dictionaries"].empty(),
                    "settings changes and empty arrays persist in TOML");
            dr::write_file(config_root / "config.toml", "# manual edits\n[application]\nlibrarySort = 'title'\n[window]\nwidthRatio = 0.65\nheightRatio = 0.75\n");
            auto manual = reopened.settings();
            require(manual["application"]["librarySort"] == "title" && manual["window"]["widthRatio"] == 0.65 &&
                        manual["reading"] == defaults["reading"], "manual TOML edits load with defaults for omitted settings");
            const std::string broken = "[application\nlibrarySort = 'title'\n";
            dr::write_file(config_root / "config.toml", broken);
            rejects([&] { reopened.save_settings({{"application", {{"librarySort", "read"}}}}); },
                    "malformed TOML is reported before saving");
            require(dr::read_file(config_root / "config.toml") == broken, "malformed TOML is never overwritten");
            rejects([&] { dr::parse_settings_toml("[window]\nwidthRatio = 'wide'\n"); }, "window ratios must be numeric");
        }

        require(defaults["application"]["librarySort"] == "read", "library defaults to recently read");
        for (const auto *sort : {"added", "read", "title", "author"})
        {
            library.save_settings({{"application", {{"librarySort", sort}}}});
            dr::Library reopened(root / "library");
            require(reopened.settings()["application"]["librarySort"] == sort,
                    "library sort survives reopening the library");
        }
        rejects([&] { library.save_settings({{"application", {{"librarySort", "invalid"}}}}); },
                "invalid library sort is rejected");
        require(defaults["application"]["shell"] == "webview2" && defaults["reading"]["mode"] == "paged",
                "settings defaults");
        require(defaults["application"]["theme"] == "dark" && defaults["reading"]["theme"] == "dark",
                "both themes default to dark");
        require(defaults["reading"]["fontFamily"] == "微软雅黑" && defaults["reading"]["fontSize"] == 20 &&
                    defaults["reading"]["layout"] == "double" && defaults["reading"]["animation"] == "turn-fold" &&
                    defaults["reading"]["animationDuration"] == 600 && defaults["reading"]["turnDuration"] == 500 &&
                    defaults["reading"]["publisherStyles"] == true && defaults["reading"]["showChapterTitle"] == false &&
                    defaults["reading"]["showPagination"] == false,
                "defaults capture current reading preferences");
        require(defaults["reading"]["autoHideProgress"] == false &&
                    dr::patch_settings(defaults, {{"reading", {{"autoHideProgress", true}}}})["reading"]["autoHideProgress"] == true,
                "footer auto hide defaults off and can persist");
        rejects([&] { dr::patch_settings(defaults, {{"reading", {{"autoHideProgress", "yes"}}}}); }, "footer auto hide requires boolean");
        require(dr::normalize_settings(defaults) == defaults, "default themes survive settings normalization");
        require(dr::patch_settings(defaults, {{"reading", {{"theme", "light"}}}})["application"]["theme"] == "dark",
                "reading theme changes leave the application theme alone");
        require(!defaults["reading"]["tocPinned"].get<bool>(), "sidebar defaults to auto-hide");
        auto pinned_settings = library.save_settings({{"reading", {{"tocPinned", true}}}});
        require(pinned_settings["reading"]["tocPinned"].get<bool>() &&
                    library.settings()["reading"]["tocPinned"].get<bool>(), "sidebar pin preference persists");
        rejects([&] { library.save_settings({{"reading", {{"tocPinned", "true"}}}}); },
                "sidebar pin requires a boolean");
        require(defaults["reading"]["tocWidth"] == 378, "sidebar starts at its default width");
        auto wide_sidebar = library.save_settings({{"reading", {{"tocWidth", 420}}}});
        require(wide_sidebar["reading"]["tocWidth"] == 420 && library.settings()["reading"]["tocWidth"] == 420,
                "a dragged sidebar width persists");
        require(dr::patch_settings(defaults, {{"reading", {{"tocWidth", 100}}}})["reading"]["tocWidth"] == 220 &&
                    dr::patch_settings(defaults, {{"reading", {{"tocWidth", 2000}}}})["reading"]["tocWidth"] == 640 &&
                    dr::patch_settings(defaults, {{"reading", {{"tocWidth", 300.6}}}})["reading"]["tocWidth"] == 301,
                "sidebar width is clamped to whole pixels between 220 and 640");
        rejects([&] { library.save_settings({{"reading", {{"tocWidth", "420"}}}}); }, "sidebar width requires a number");
        auto scroll_preferences = dr::normalize_settings(
            {{"version", 2}, {"reading", {{"mode", "scroll"}}}});
        require(scroll_preferences["reading"]["mode"] == "scroll",
                "preserve an explicitly saved scroll preference");
        auto customized = dr::patch_settings(
            defaults, {{"application", {{"theme", "dark"}, {"animations", false}}},
                       {"reading", {{"fontSize", 24}, {"lineHeight", 2.2}, {"animation", "turn"}}}});
        require(customized["application"]["theme"] == "dark" &&
                    customized["reading"]["fontSize"] == 24 &&
                    customized["reading"]["animation"] == "turn",
                "settings patch");
        require(defaults["application"]["bookOpeningAnimation"] == "circles" &&
                    dr::patch_settings(defaults, {{"application", {{"bookOpeningAnimation", "book"}}}})
                        ["application"]["bookOpeningAnimation"] == "book",
                "opening animation choice defaults and persistence");
        require(dr::patch_settings(defaults, {{"application", {{"bookOpeningAnimation", "cover"}}}})
                    ["application"]["bookOpeningAnimation"] == "cover",
                "full height cover opening choice persists");
        require(dr::patch_settings(defaults, {{"application", {{"bookOpeningAnimation", "board"}}}})
                    ["application"]["bookOpeningAnimation"] == "board",
                "hardback cover opening choice persists");
        {
            auto folded = dr::patch_settings(defaults, {{"reading", {{"animation", "turn-fold"}, {"doubleAnimation", "turn-fold-edge"}}}});
            require(folded["reading"]["animation"] == "turn-fold" && folded["reading"]["doubleAnimation"] == "turn-fold-edge",
                    "fold page turn persists for single and double layouts");
        }
        rejects([&] { dr::patch_settings(defaults, {{"application", {{"bookOpeningAnimation", "invalid"}}}}); },
                "reject invalid opening animation choices");
        auto opening_only = dr::patch_settings(defaults, {{"application", {{"animations", false}, {"bookOpeningEnabled", true}}}});
        require(!opening_only["application"]["animations"].get<bool>() &&
                    opening_only["application"]["bookOpeningEnabled"].get<bool>(),
                "book opening has an independent enable switch");
        require(!dr::normalize_settings({{"application", {{"animations", false}}}})
                     ["application"]["bookOpeningEnabled"].get<bool>(),
                "old settings preserve disabled opening animations during migration");
        require(dr::normalize_settings(opening_only)["application"]["bookOpeningEnabled"].get<bool>(),
                "explicit independent opening preference survives normalization");
        require(defaults["application"]["bookClosingEnabled"].get<bool>() &&
                    !dr::patch_settings(defaults, {{"application", {{"bookClosingEnabled", false}}}})
                         ["application"]["bookClosingEnabled"].get<bool>() &&
                    dr::normalize_settings({{"application", {{"animations", false}}}})
                        ["application"]["bookClosingEnabled"].get<bool>(),
                "book closing has its own switch, on by default and for older settings");
        rejects([&] { dr::patch_settings(defaults, {{"application", {{"bookClosingEnabled", "yes"}}}}); },
                "reject a non-boolean closing switch");
        auto closing_style = [](const dr::Json& source) {
            return dr::normalize_settings(source)["application"]["bookClosingAnimation"].get<std::string>();
        };
        require(defaults["application"]["bookClosingAnimation"] == "cover" &&
                    dr::patch_settings(defaults, {{"application", {{"bookClosingAnimation", "board"}}}})
                            ["application"]["bookClosingAnimation"] == "board" &&
                    dr::patch_settings(defaults, {{"application", {{"bookOpeningAnimation", "book"}}}})
                            ["application"]["bookClosingAnimation"] == "cover",
                "book closing has its own style, independent of the opening style");
        require(closing_style({{"application", {{"bookOpeningAnimation", "board"}}}}) == "board" &&
                    closing_style({{"application", {{"bookOpeningAnimation", "circles"}}}}) == "cover" &&
                    closing_style({{"application", {{"bookOpeningAnimation", "cover"}, {"bookClosingAnimation", "none"}}}}) == "none",
                "older settings keep the closing style that followed the opening style");
        rejects([&] { dr::patch_settings(defaults, {{"application", {{"bookClosingAnimation", "circles"}}}}); },
                "the coloured circles have no closing animation");
        rejects([&] { dr::patch_settings(defaults, {{"application", {{"bookOpeningEnabled", "false"}}}}); },
                "reject invalid opening enable switches");
        auto legacy_corner = dr::normalize_settings(
            {{"version", 2}, {"reading", {{"fontSize", 26}, {"animation", "turn-bottom"}}}});
        require(legacy_corner["reading"]["animation"] == "turn" && legacy_corner["reading"]["fontSize"] == 26,
                "saved bottom-corner turns migrate without discarding other settings");
        require(legacy_corner["reading"]["turnDuration"] == 500 &&
                    dr::patch_settings(defaults, {{"reading", {{"turnDuration", 5000}}}})["reading"]["turnDuration"] == 2000 &&
                    dr::patch_settings(defaults, {{"reading", {{"turnDuration", 1234}}}})["reading"]["turnDuration"] == 1234,
                "page turns default to 500 ms and keep a custom duration within 300-2000 ms");
        require(dr::patch_settings(defaults, {{"reading", {{"animationDuration", 1200}}}})["reading"]["animationDuration"] == 1200 &&
                    dr::patch_settings(defaults, {{"reading", {{"animationDuration", 5000}}}})["reading"]["animationDuration"] == 1500,
                "slides, covers and fades keep a custom duration up to 1500 ms");
        for (const char *effect : {"slide", "cover", "fade"})
            require(dr::patch_settings(defaults, {{"reading", {{"doubleAnimation", effect}}}})["reading"]["doubleAnimation"] == effect,
                    "two-page spreads also slide, cover and fade");
        require(defaults["application"]["highlightColors"].size() == 5 &&
                    dr::patch_settings(defaults, {{"application", {{"highlightColors", {"#ABCDEF", "#fbf3db"}}}}})
                            ["application"]["highlightColors"][0] == "#abcdef" &&
                    defaults["reading"]["showBookPages"] == false &&
                    dr::patch_settings(defaults, {{"reading", {{"theme", "night"}, {"animation", "cover"}}}})
                            ["reading"]["animation"] == "cover",
                "highlight palette, whole-book pages, new themes and the cover animation");
        rejects([&] { dr::patch_settings(defaults, {{"application", {{"highlightColors", {"yellow"}}}}}); },
                "highlight palette entries must be #rrggbb");
        require(defaults["application"]["underlineColor"] == "#f4dfeb" &&
                    dr::patch_settings(defaults, {{"application", {{"underlineColor", "#A1B2C3"}}}})
                            ["application"]["underlineColor"] == "#a1b2c3",
                "the underline colour is remembered separately");
        rejects([&] { dr::patch_settings(defaults, {{"application", {{"underlineColor", "blue"}}}}); },
                "underline colours must be #rrggbb");
        {
            auto offsets = dr::patch_settings(defaults, {{"application", {{"underlineOffset", 5.5}, {"pdfUnderlineOffset", 40}}}});
            require(defaults["application"]["underlineOffset"] == 3 && defaults["application"]["pdfUnderlineOffset"] == 1 &&
                        offsets["application"]["underlineOffset"] == 5.5 && offsets["application"]["pdfUnderlineOffset"] == 12 &&
                        dr::patch_settings(defaults, {{"application", {{"pdfUnderlineOffset", -3}}}})["application"]["pdfUnderlineOffset"] == 0,
                    "EPUB and PDF underline offsets are separate px settings, clamped to 0-12");
            rejects([&] { dr::patch_settings(defaults, {{"application", {{"underlineOffset", "3px"}}}}); },
                    "underline offsets must be numbers");
            // Settings saved before the offsets existed take the defaults.
            auto old = dr::normalize_settings({{"application", {{"theme", "dark"}}}});
            require(old["application"]["underlineOffset"] == 3 && old["application"]["pdfUnderlineOffset"] == 1,
                    "older settings get the default underline offsets");
        }
        auto immersive = dr::patch_settings(defaults, {{"reading", {
            {"showToolbar", false}, {"showToc", false}, {"showChapterTitle", false},
            {"showPagination", false}, {"showProgress", false}, {"fullBackground", true}, {"fullWidth", true},
            {"paddingTop", 0}, {"paddingBottom", 80}, {"paddingLeft", 10}, {"paddingRight", 90}}}});
        require(!immersive["reading"]["showToolbar"].get<bool>() && immersive["reading"]["fullWidth"] &&
                    immersive["reading"]["paddingTop"] == 0 && immersive["reading"]["paddingRight"] == 90,
                "immersive settings and independent margins");
        auto migrated_margins = dr::normalize_settings({{"reading", {{"paddingX", 62}, {"paddingY", 28}}}});
        require(migrated_margins["reading"]["paddingLeft"] == 62 && migrated_margins["reading"]["paddingRight"] == 62 &&
                    migrated_margins["reading"]["paddingTop"] == 28 && migrated_margins["reading"]["paddingBottom"] == 28,
                "legacy horizontal and vertical margins migrate without losing customization");
        rejects([&] { dr::patch_settings(defaults, {{"reading", {{"showToolbar", "false"}}}}); },
                "immersive switches require boolean values");
        require(defaults["reading"]["background"] == "plain" &&
                    dr::patch_settings(defaults, {{"reading", {{"background", "linen"}}}})["reading"]["background"] == "linen" &&
                    dr::normalize_settings({{"reading", {{"theme", "dark"}}}})["reading"]["background"] == "plain",
                "page backgrounds default to plain, and settings saved before them load as plain");
        rejects([&] { dr::patch_settings(defaults, {{"reading", {{"background", "marble"}}}}); },
                "page backgrounds are limited to the built-in textures");
        auto legacy = dr::normalize_settings(
            {{"shell", "direct2d"}, {"theme", "sepia"}, {"fontSize", 22}, {"mode", "paged"}});
        require(legacy["application"]["shell"] == "direct2d" &&
                    legacy["application"]["theme"] == "sepia" &&
                    legacy["reading"]["fontSize"] == 22 && legacy["reading"]["mode"] == "paged",
                "legacy settings migration");
        rejects([&] { dr::patch_settings(defaults, {{"reading", {{"mode", "invalid"}}}}); },
                "invalid reading mode");
        require(dr::patch_settings(defaults, {{"application", {{"shell", "webview2"}}}})["application"]["shell"] == "webview2",
                "the WebView2-drawn title bar is a saved shell choice");
        rejects([&] { dr::patch_settings(defaults, {{"application", {{"shell", "electron"}}}}); },
                "title bar shells are limited to the built-in ones");
        require(defaults["application"]["titleMode"] == "app" && defaults["application"]["titleText"] == "",
                "the window title defaults to the plain DR Reader");
        {
            const auto titled = dr::patch_settings(
                defaults, {{"application", {{"titleMode", "custom"}, {"titleText", "我的书房 · 夜读"}}}});
            require(titled["application"]["titleMode"] == "custom" &&
                        titled["application"]["titleText"] == "我的书房 · 夜读",
                    "a custom window title is saved");
            require(dr::patch_settings(defaults, {{"application", {{"titleMode", "book"}}}})["application"]["titleMode"] == "book",
                    "the book-title window title is a saved choice");
            require(dr::normalize_settings({{"application", {{"theme", "dark"}}}})["application"]["titleMode"] == "app",
                    "settings saved before the title option default to DR Reader");
        }
        rejects([&] { dr::patch_settings(defaults, {{"application", {{"titleMode", "path"}}}}); },
                "window title modes are limited to the built-in ones");
        rejects([&] { dr::patch_settings(defaults, {{"application", {{"titleText", "a\nb"}}}}); },
                "a custom window title cannot contain line breaks");
        rejects([&] { dr::patch_settings(defaults, {{"application", {{"titleText", std::string(257, 'x')}}}}); },
                "a custom window title is limited in length");
        rejects([&] { dr::patch_settings(defaults, {{"application", {{"titleText", 3}}}}); },
                "a custom window title must be text");
        auto dictionary = dr::patch_settings(
            defaults,
            {{"application",
              {{"dictionaries",
                {{{"id", "custom"}, {"name", "测试"}, {"url", "https://example.com/?q={text}"},
                  {"enabled", true}}}}}}});
        auto lookup = dr::dictionary_url(dictionary, "custom", "阅读 & 笔记/测试");
        require(lookup.find("example.com") != std::string::npos &&
                    lookup.find("&amp;") == std::string::npos &&
                    lookup.find("%2F") != std::string::npos,
                "dictionary URL encoding");
        rejects([&] { library.save_position(id, {{"chapter", -1}}); }, "invalid progress");
        require(library.export_notes(id).empty(), "a book without notes has nothing to export");
        library.save_annotation(id, {{"chapter", 1}, {"href", annotation_href},
                                    {"start", 0}, {"end", 8}, {"quote", "结尾文字\n第二行"},
                                    {"style", "underline"}, {"note", "重点 *内容* <tag>\n下一行"}});
        const auto markdown = library.export_notes_markdown(id);
        require(markdown.starts_with("# 测试书\n") && markdown.find("> 结尾文字\n> 第二行") != markdown.npos &&
                    markdown.find("标注：下划线") != markdown.npos && markdown.find("重点 \\*内容\\* \\<tag\\>") != markdown.npos,
                "Markdown export contains the book, quoted passage, mark type and safely escaped multiline note");
        rejects([&] { library.export_notes("../invalid"); }, "export rejects an unsafe book ID");
        {
            library.save_annotation(id, {{"chapter", 1}, {"href", annotation_href},
                {"start", 8}, {"end", 10}, {"quote", "🚀"}, {"prefix", "正文前"}, {"suffix", "正文后"},
                {"style", "highlight"}, {"color", "#ddedea"}, {"note", "中文与 emoji 🚀\n<tag> & \"引号\""}});
            library.save_annotation(id, {{"chapter", 1}, {"href", annotation_href},
                {"start", 10}, {"end", 12}, {"quote", "笔记"}, {"style", "note"}, {"note", "只留笔记"}});
            const auto original = library.annotations(id);
            const auto backup = library.export_notes(id);
            const auto archive = dr::Json::parse(backup);
            require(archive["type"] == "dr-reader-notes" && archive["version"] == 1 &&
                        archive["book"]["id"] == id && archive["annotations"] == original,
                    "versioned backup preserves all annotation data");
            dr::Json restored_snapshot;
            {
                dr::Library restored(root / "notes-restore");
                require(restored.import_book(epub)["id"] == id, "backup targets the same original EPUB in another library");
                restored.save_position(id, {{"chapter", 1}, {"ratio", 0.37}});
                restored.save_shelves(literature);
                restored.toggle_bookmark(id, {{"chapter", 1}, {"ratio", 0.6}, {"title", "保留书签"}});
                const auto local = restored.save_annotation(id, {{"chapter", 1}, {"href", annotation_href},
                    {"start", 20}, {"end", 22}, {"quote", "本地"}, {"note", "保留已有笔记"}});
                const auto book_before = restored.get(id), shelves_before = restored.shelves();
                require(restored.import_notes(id, backup) == dr::Json({{"imported", 3}, {"skipped", 0}}),
                        "import restores every annotation in a separate library");
                auto notes = restored.annotations(id);
                require(notes.size() == 4 && std::find(notes.begin(), notes.end(), local) != notes.end(),
                        "import adds notes without deleting local notes");
                for (const auto &note : original)
                    require(std::find(notes.begin(), notes.end(), note) != notes.end(),
                            "round trip preserves IDs, UTF-16 offsets, contexts, styles, colors, text and timestamps");
                require(restored.import_notes(id, backup) == dr::Json({{"imported", 0}, {"skipped", 3}}),
                        "repeated import is idempotent");
                auto edited = original[0]; edited["note"] = "本地修改优先";
                const auto saved_edit = restored.save_annotation(id, edited);
                restored.import_notes(id, backup);
                notes = restored.annotations(id);
                require(std::find(notes.begin(), notes.end(), saved_edit) != notes.end(), "old backup never overwrites local edits");
                auto invalid = archive;
                invalid["version"] = 2;
                rejects([&] { restored.import_notes(id, invalid.dump()); }, "unknown backup version rejected");
                invalid = archive; invalid["book"]["id"] = "another-book";
                rejects([&] { restored.import_notes(id, invalid.dump()); }, "backup for another EPUB rejected");
                invalid = archive; invalid["book"]["chapters"][0] = "different-layout.xhtml";
                rejects([&] { restored.import_notes(id, invalid.dump()); }, "changed chapter layout rejected");
                invalid = archive; invalid["annotations"][0]["href"] = "wrong-chapter.xhtml";
                rejects([&] { restored.import_notes(id, invalid.dump()); }, "foreign chapter anchor rejected");
                invalid = archive; invalid["annotations"][0]["start"] = 0.5;
                rejects([&] { restored.import_notes(id, invalid.dump()); }, "fractional text positions rejected");
                invalid = archive; invalid["annotations"][0]["createdAt"] = uint64_t(-1);
                rejects([&] { restored.import_notes(id, invalid.dump()); }, "overflowing timestamp rejected even for duplicate ID");
                // The first row is inserted before the second fails SQLite-side validation.
                // Both rows must roll back, including with the same import retried later.
                invalid = archive;
                invalid["annotations"] = dr::Json::array({original[0], original[1]});
                invalid["annotations"][0]["id"] = "rollback-first";
                invalid["annotations"][1]["id"] = "rollback-second";
                invalid["annotations"][1]["color"] = "invalid-color";
                rejects([&] { restored.import_notes(id, invalid.dump()); }, "invalid batch fails atomically");
                require(restored.annotations(id) == notes, "a failed batch leaves no partial annotation writes");
                invalid["annotations"][1]["color"] = original[1]["color"];
                require(restored.import_notes(id, invalid.dump()) == dr::Json({{"imported", 2}, {"skipped", 0}}),
                        "a corrected batch can be retried after rollback");
                invalid = archive; invalid["annotations"] = dr::Json::array();
                require(restored.import_notes(id, invalid.dump()) == dr::Json({{"imported", 0}, {"skipped", 0}}),
                        "empty backup is a no-op");
                require(restored.import_notes(id, std::string("\xef\xbb\xbf") + backup)["skipped"] == 3,
                        "UTF-8 BOM backup is accepted");
                invalid = archive;
                invalid["annotations"] = dr::Json::array({original[0], original[0]});
                for (auto &note : invalid["annotations"]) note["id"] = "duplicate-within-file";
                require(restored.import_notes(id, invalid.dump()) == dr::Json({{"imported", 1}, {"skipped", 1}}),
                        "duplicate IDs inside a backup are imported once");
                {
                    dr::AnnotationStore store(root / "notes-restore" / "reader.sqlite3");
                    auto foreign = original[0]; foreign.erase("id");
                    const auto saved_foreign = store.save("another-book", foreign);
                    invalid = archive; invalid["annotations"][0]["id"] = saved_foreign["id"];
                    const auto before_collision = restored.annotations(id);
                    rejects([&] { restored.import_notes(id, invalid.dump()); }, "ID collision with another book rejected");
                    require(restored.annotations(id) == before_collision && store.list("another-book")[0] == saved_foreign,
                            "ID collision preserves both books");
                }
                rejects([&] { restored.import_notes(id, "{broken json"); }, "broken backup rejected");
                rejects([&] { restored.import_notes(id, markdown); }, "legacy Markdown is not guessed into positions");
                rejects([&] { restored.import_notes(id, std::string(dr::Library::notes_max_bytes + 1, ' ')); },
                        "oversized backup rejected");
                require(restored.get(id) == book_before && restored.shelves() == shelves_before,
                        "import preserves reading position, bookmarks, categories and metadata");
                require(library.annotations(id) == original, "source library is unchanged by restoration");
                restored_snapshot = restored.annotations(id);
            }
            dr::Library reopened(root / "notes-restore");
            require(reopened.annotations(id) == restored_snapshot, "restored annotations persist after reopening the library");
        }
        {
            // AI 问书 conversations: saved per book, summarised, exported and restored with the notes.
            const auto messages = dr::Json::array({
                {{"role", "user"}, {"text", "这句话想表达什么？"}, {"quote", "结尾文字"}},
                {{"role", "assistant"}, {"text", "## 要点\n回答 *Markdown*"}, {"agent", "claude"}, {"label", "Claude Code"},
                 {"model", "opus"}, {"effort", "high"}}});
            const auto first = library.save_agent_session(id, {{"id", "session-one"}, {"title", "这句话想表达什么？"}, {"messages", messages}});
            require(first["messages"].size() == 2 && first["messages"][1]["effort"] == "high" && first["messages"][0]["quote"] == "结尾文字" &&
                        first["messages"][1]["stopped"] == false && first["createdAt"].get<int64_t>() > 0 && first["bookId"] == id,
                    "conversation saved with its messages");
            auto longer = messages;
            longer.push_back({{"role", "user"}, {"text", "再举个例子"}});
            longer.push_back({{"role", "assistant"}, {"text", "例子"}, {"stopped", true}, {"label", "Codex"}, {"agent", "codex"}});
            library.save_agent_session(id, {{"id", "session-two"}, {"title", "第二段"}, {"messages", messages}});
            library.save_agent_session(id, {{"id", "session-one"}, {"title", "这句话想表达什么？"}, {"messages", longer}});
            auto list = library.agent_sessions(id);
            auto one = std::find_if(list.begin(), list.end(), [](auto &session) { return session["id"] == "session-one"; });
            require(list.size() == 2 && one != list.end() && (*one)["messageCount"] == 4 && !one->contains("messages"),
                    "summaries count messages without loading them");
            require(library.agent_session(id, "session-one")["messages"][3]["stopped"] == true, "a later save replaces the messages");
            rejects([&] { library.agent_session(id, "missing"); }, "missing conversation");
            rejects([&] { library.agent_sessions("../invalid"); }, "conversations need a valid book");
            rejects([&] { library.save_agent_session(id, {{"id", "bad id"}, {"messages", messages}}); }, "unsafe conversation id");
            rejects([&] { library.save_agent_session(id, {{"id", "x"}, {"messages", dr::Json::array()}}); }, "empty conversation");
            auto invalid_messages = messages;
            invalid_messages[0]["role"] = "system";
            rejects([&] { library.save_agent_session(id, {{"id", "x"}, {"messages", invalid_messages}}); }, "unknown role");
            invalid_messages = messages;
            invalid_messages[1]["model"] = "a;b";
            rejects([&] { library.save_agent_session(id, {{"id", "x"}, {"messages", invalid_messages}}); }, "unsafe model in a conversation");
            require(library.agent_sessions(id).size() == 2, "rejected conversations are not saved");

            const auto backup = dr::Json::parse(library.export_notes(id));
            require(backup["conversations"].size() == 2 && backup["conversations"][0]["id"] == "session-one" &&
                        backup["conversations"][0]["messages"].size() == 4 && !backup["conversations"][0].contains("messageCount"),
                    "the backup carries every conversation");
            const auto text = library.export_notes_markdown(id);
            require(text.find("## AI 问书") != text.npos && text.find("**读者**：这句话想表达什么？") != text.npos &&
                        text.find("> 结尾文字") != text.npos && text.find("#### 要点") != text.npos &&
                        text.find("**Codex**（回答被中途停止）：") != text.npos,
                    "Markdown export appends the conversations with demoted headings");
            {
                dr::Library restored(root / "conversation-restore");
                restored.import_book(epub);
                auto result = restored.import_notes(id, backup.dump());
                require(result["conversationsImported"] == 2 && result["conversationsSkipped"] == 0 && result["imported"] == backup["annotations"].size(),
                        "import restores conversations together with the notes");
                require(restored.agent_session(id, "session-one") == library.agent_session(id, "session-one"),
                        "round trip preserves conversation text, settings and timestamps");
                restored.save_agent_session(id, {{"id", "session-two"}, {"title", "本地修改"}, {"messages", messages}});
                result = restored.import_notes(id, backup.dump());
                require(result["conversationsImported"] == 0 && result["conversationsSkipped"] == 2 &&
                            restored.agent_session(id, "session-two")["title"] == "本地修改",
                        "import never overwrites local conversations");
                auto invalid = backup;
                invalid["conversations"][0]["id"] = "new-one";
                invalid["conversations"][1]["id"] = "new-two";
                invalid["conversations"][1]["messages"][0]["role"] = "system";
                const auto sessions_before = restored.agent_sessions(id);
                rejects([&] { restored.import_notes(id, invalid.dump()); }, "an invalid conversation fails the import");
                require(restored.agent_sessions(id) == sessions_before, "a failed import writes no conversation");
                invalid = backup;
                invalid["conversations"][0]["bookId"] = "another-book";
                rejects([&] { restored.import_notes(id, invalid.dump()); }, "conversations of another book rejected");
                invalid = backup;
                invalid.erase("conversations");
                require(!restored.import_notes(id, invalid.dump()).contains("conversationsImported"), "backups without conversations import as before");
            }
            library.remove_agent_session(id, "session-two");
            require(library.agent_sessions(id).size() == 1, "a conversation can be deleted");
            rejects([&] { library.remove_agent_session(id, "session-two"); }, "a deleted conversation is gone");
        }
        library.toggle_bookmark(id, {{"chapter", 1}, {"ratio", 0.4}});
        rejects([&] { library.remove_book("../library"); }, "reject unsafe deletion ID");
        require(library.list().size() == 1, "invalid deletion preserves library");
        {
            dr::AnnotationStore store(root / "library" / "reader.sqlite3");
            store.toggle_bookmark("another-book", {{"chapter", 0}, {"ratio", 0.2}});
            store.save_agent_session("another-book", {{"id", "other-session"}, {"messages", {{{"role", "user"}, {"text", "问"}}}}});
            require(!store.agent_sessions(id).empty(), "the book has a conversation before deletion");
            library.remove_book(id);
            require(store.list(id).empty() && store.bookmarks(id).empty() && store.agent_sessions(id).empty(), "delete book reading data and conversations");
            require(store.bookmarks("another-book").size() == 1 && store.agent_sessions("another-book").size() == 1, "preserve other book data");
        }
        require(library.list().empty() && !dr::fs::exists(root / "library" / "books" / id),
                "delete removes library entry and extracted files");
        require(dr::fs::exists(epub), "delete preserves original EPUB");
        rejects([&] { library.get(id); }, "deleted book cannot open");
        rejects([&] { library.remove_book(id); }, "missing book deletion reports error");
        {
            dr::Library reopened(root / "library");
            require(reopened.list().empty(), "deletion survives restart");
            auto reimported = reopened.import_book(epub);
            require(reimported.value("lastRead", 0) == 0 && reopened.annotations(id).empty() &&
                        reopened.get(id)["bookmarks"].empty(), "reimport starts with clean reading data");
            reopened.toggle_bookmark(id, {{"chapter", 1}, {"ratio", 0.2}});
            const auto batch = reopened.remove_books(dr::Json::array({"../library", id, id, "0000000000000000"}));
            require(batch["deleted"] == dr::Json::array({id}), "batch deletion removes each listed book once");
            require(batch["errors"].size() == 2 && batch["errors"][0]["id"] == "../library",
                    "batch deletion reports unsafe and missing IDs without stopping");
            require(reopened.list().empty() && dr::AnnotationStore(root / "library" / "reader.sqlite3").bookmarks(id).empty() &&
                        dr::fs::exists(epub),
                    "batch deletion clears reading data and keeps the original EPUB");
            rejects([&] { reopened.remove_books(dr::Json::object()); }, "batch deletion requires a list");
        }
        }
        {
            // 设置 → 书库: a folder of books, known by absolute path; deleted files are tidied away.
            auto book_file = [](const dr::fs::path &path, const std::string &title) {
                dr::fs::create_directories(path.parent_path());
                zip(path, {{"mimetype", "application/epub+zip"},
                           {"META-INF/container.xml", R"(<container><rootfiles><rootfile full-path="OPS/package.opf"/></rootfiles></container>)"},
                           {"OPS/package.opf", "<package xmlns:dc=\"urn:dc\"><metadata><dc:title>" + title +
                                                   R"(</dc:title></metadata><manifest><item id="c" href="c.xhtml" media-type="application/xhtml+xml"/></manifest><spine><itemref idref="c"/></spine></package>)"},
                           {"OPS/c.xhtml", "<html><head><title>" + title + "</title></head><body><p>" + title + "的正文。</p></body></html>"}});
            };
            const auto folder = root / "书库文件夹", other = root / "书库文件夹2";
            book_file(folder / "甲.epub", "甲");
            book_file(folder / "子目录" / "乙.EPUB", "乙");
            book_file(other / "丙.epub", "丙");
            dr::write_file(folder / "空.epub", "");
            dr::write_file(folder / "说明.txt", "not a book");
            dr::Library library(root / "folder-library");
            rejects([&] { library.folder_scan({}); }, "refresh needs a chosen folder");
            rejects([&] { library.folder_scan(root / "no-such-folder"); }, "refresh needs an existing folder");
            auto scan = library.folder_scan(folder);
            require(scan["pending"].size() == 2 && scan["skipped"] == 0, "scan lists the book files below the folder, not empty or other files");
            rejects([&] { library.folder_add(folder, other / "丙.epub"); }, "a file outside the folder (even with the folder name as prefix) is rejected");
            rejects([&] { library.folder_add(folder, folder / "说明.txt"); }, "a non-book file is rejected");
            std::string first_id;
            for (const auto &path : scan["pending"])
            {
                auto added = library.folder_add(folder, dr::path8(path.get<std::string>()));
                require(added["created"] == true && !added["book"]["source"].get<std::string>().empty(), "a new folder book records its source");
                if (first_id.empty()) first_id = added["book"]["id"];
            }
            require(library.list().size() == 2, "both folder books imported");
            scan = library.folder_scan(folder);
            require(scan["pending"].empty() && scan["skipped"] == 2, "a second refresh skips files imported before");
            // The same path in another letter case is the same file on Windows.
            auto upper = dr::utf8(folder / "甲.epub");
            std::transform(upper.begin(), upper.end(), upper.begin(), [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
            require(library.folder_add(folder, dr::path8(upper))["created"] == false && library.list().size() == 2, "re-adding a known file does not duplicate the book");
            // A copy of a known book under a new name is linked, not imported again, and then skipped.
            dr::fs::copy_file(folder / "甲.epub", folder / "甲 副本.epub");
            scan = library.folder_scan(folder);
            require(scan["pending"].size() == 1, "a new path is pending even with known content");
            require(library.folder_add(folder, dr::path8(scan["pending"][0].get<std::string>()))["created"] == false, "known content links the new path");
            require(library.folder_scan(folder)["pending"].empty() && library.list().size() == 2, "a linked file is skipped next time");
            // Tidy-up: nothing is gone yet.
            require(library.folder_tidy()["books"].empty(), "nothing to tidy while every file exists");
            // 甲 moved: its book follows the copy, with its reading position.
            std::string jia_id, yi_id;
            for (const auto &book : library.list()) (book["title"] == "甲" ? jia_id : yi_id) = book["id"].get<std::string>();
            library.save_position(jia_id, {{"chapter", 0}, {"ratio", 0.5}});
            library.toggle_bookmark(yi_id, {{"chapter", 0}, {"ratio", 0.3}});
            dr::fs::remove(folder / "甲.epub");
            require(library.folder_tidy()["books"].empty(), "a moved book follows its other copy instead of being removed");
            require(dr::fs::path(dr::path8(library.get(jia_id)["source"].get<std::string>())).filename() == (folder / "甲 副本.epub").filename() &&
                        library.get(jia_id)["position"]["ratio"] == 0.5, "the moved book keeps its position");
            // 乙 deleted: listed first, removed only when confirmed.
            dr::fs::remove(folder / "子目录" / "乙.EPUB");
            auto review = library.folder_tidy();
            require(review["books"].size() == 1 && review["books"][0]["id"] == yi_id && library.list().size() == 2, "the review lists the gone book and removes nothing");
            const auto ids = dr::Json::array({yi_id, jia_id});
            auto tidied = library.folder_tidy(&ids);
            require(tidied["removed"] == dr::Json::array({yi_id}) && library.list().size() == 1, "tidy removes only the listed books whose file is gone");
            require(dr::AnnotationStore(root / "folder-library" / "reader.sqlite3").bookmarks(yi_id).empty(), "tidy clears the removed book's reading data");
            // A hand-imported book is never tidied away, even when its file is deleted.
            library.import_book(other / "丙.epub");
            dr::fs::remove(other / "丙.epub");
            require(library.folder_tidy()["books"].empty() && library.list().size() == 2, "books without a folder source are left alone");
            // A folder book deleted in the app is not brought back by a refresh.
            book_file(folder / "丁.epub", "丁");
            const auto ding = library.folder_add(folder, folder / "丁.epub")["book"]["id"].get<std::string>();
            library.remove_book(ding);
            require(library.folder_scan(folder)["pending"].empty(), "a book deleted in the app stays out on refresh");
            dr::fs::remove(folder / "丁.epub");
            library.folder_tidy();
            book_file(folder / "丁.epub", "丁");
            require(library.folder_scan(folder)["pending"].size() == 1, "once tidied, a file put back at that path is new again");
            // A folder that cannot be reached keeps its books.
            dr::fs::rename(folder, root / "书库文件夹-unplugged");
            require(library.folder_tidy()["books"].empty() && library.list().size() == 2, "books on an unreachable folder are kept");
            auto settings = dr::patch_settings(dr::default_settings(), {{"application", {{"libraryFolder", "D:\\电子书\\书库"}}}});
            require(dr::parse_settings_toml(dr::format_settings_toml(settings))["application"]["libraryFolder"] == "D:\\电子书\\书库",
                    "the library folder survives the TOML round trip");
            rejects([] { dr::patch_settings(dr::default_settings(), {{"application", {{"libraryFolder", "relative\\books"}}}}); }, "the library folder must be absolute");
            require(dr::default_settings()["application"]["libraryFolder"] == "", "no library folder by default");
        }
        {
            // A collection file holding three stories, each its own TOC entry (as 王小波全集 puts
            // 这辈子 … 地久天长 in one XHTML). Notes and bookmarks belong to the story, not the file.
            const auto collection = root / "collection.epub";
            const std::string padding(400, 'x');
            zip(collection,
                {{"META-INF/container.xml", R"(<container><rootfiles><rootfile full-path="OPS/package.opf"/></rootfiles></container>)"},
                 {"OPS/package.opf",
                  R"(<package xmlns:dc="urn:dc"><metadata><dc:title>合集</dc:title></metadata><manifest><item id="c" href="stories.xhtml" media-type="application/xhtml+xml"/><item id="nav" href="nav.xhtml" properties="nav" media-type="application/xhtml+xml"/></manifest><spine><itemref idref="c"/></spine></package>)"},
                 {"OPS/stories.xhtml",
                  "<html><head><title>合集</title></head><body><h2>第一篇</h2><p>开篇的句子。" + padding +
                      "</p><h2 id=\"s2\">第二篇</h2><p>" + padding + "</p><h2 id=\"s3\"><span>第三篇</span></h2><p>" + padding +
                      "第三篇里的句子。</p></body></html>"},
                 {"OPS/nav.xhtml",
                  R"(<html xmlns:epub="urn:epub"><body><nav epub:type="toc"><ol><li><a href="stories.xhtml">第一篇</a></li><li><a href="stories.xhtml#s2">第二篇</a></li><li><a href="stories.xhtml#s3">第三篇</a></li></ol></nav></body></html>)"}});
            dr::Library library(root / "sections");
            const auto book = library.import_book(collection);
            const auto book_id = book["id"].get<std::string>();
            require(book["chapters"].size() == 1 && book["chapters"][0]["title"] == "第一篇",
                    "the collection stays one chapter file titled by its first heading");
            const auto href = book["chapters"][0]["href"].get<std::string>();
            const auto locator = dr::SectionLocator::load(root / "sections" / "books" / book_id / "content", href, book["toc"]);
            require(locator.has_sections() && locator.title_at(0) == "第一篇" &&
                        locator.title_at(locator.text().find("第三篇里")) == "第三篇" &&
                        locator.title_at(locator.text().find("第二篇") + 1) == "第二篇",
                    "positions map to the last TOC anchor at or before them");
            // AI 问书 book search: the index maps every TOC section to its chapter file.
            const auto files = library.agent_book_files(book_id);
            require(files.size() == 2 && files[0].first == "book/index.md" && files[1].first == "book/chapters/0001.txt" &&
                        files[1].second.find("第三篇里的句子") != std::string::npos &&
                        files[0].second.find("# 《合集》") == 0 && files[0].second.find("- 第三篇（chapters/0001.txt）") != std::string::npos &&
                        dr::Library::agent_chapter_file(11) == "book/chapters/0012.txt" &&
                        dr::Library::agent_chapter_file(12344) == "book/chapters/12345.txt",
                    "the book's text and index for book search");
            // The second note's stored offset is stale, so its section comes from finding the quote.
            for (const auto &[quote, start, length] : {std::tuple{std::string("开篇的句子"), 0, 5}, std::tuple{std::string("第三篇里的句子"), 7, 7}})
                library.save_annotation(book_id, {{"chapter", 0}, {"href", href}, {"start", start}, {"end", start + length},
                                                  {"quote", quote}, {"note", ""}, {"color", "yellow"}, {"style", "highlight"}});
            const auto markdown = library.export_notes_markdown(book_id);
            const auto first = markdown.find("## 第一篇"), opening = markdown.find("开篇的句子");
            const auto third = markdown.find("## 第三篇"), closing = markdown.find("第三篇里的句子");
            require(first != std::string::npos && third != std::string::npos && first < opening && opening < third &&
                        third < closing,
                    "the Markdown export groups notes under the story holding them");
            // Bookmarks saved before this fix carry the file title; one load renames them in place.
            library.toggle_bookmark(book_id, {{"chapter", 0}, {"ratio", 0.95}, {"title", "第一篇"}});
            library.toggle_bookmark(book_id, {{"chapter", 0}, {"ratio", 0.9}, {"title", "我的书签"}});
            library.toggle_bookmark(book_id, {{"chapter", 0}, {"ratio", 0.0}, {"title", "第一篇"}});
            const auto file = root / "sections" / "books" / book_id / "book.json";
            auto stored = dr::Json::parse(dr::read_file(file));
            require(stored["bookmarkSectionVersion"] == dr::bookmark_section_version, "loaded books record the bookmark migration");
            stored.erase("bookmarkSectionVersion");
            dr::write_file(file, stored.dump(2));
            const auto marks = dr::Library(root / "sections").get(book_id)["bookmarks"];
            require(marks.size() == 3 && marks[0]["title"] == "第一篇" && marks[0]["ratio"] == 0.0 &&
                        marks[1]["title"] == "我的书签" && marks[2]["title"] == "第三篇" && marks[2]["ratio"] == 0.95,
                    "old automatic bookmark titles become their story; custom titles and positions stay");
            require(dr::Json::parse(dr::read_file(file))["bookmarkSectionVersion"] == dr::bookmark_section_version,
                    "the bookmark migration runs once");
        }
        // PDF: the engine keeps a private copy; pdf.js in the page supplies pages, outline and cover.
        {
            const auto original = root / "Lantern Notes.pdf";
            const std::string pdf = "%PDF-1.4\n% original three-page fixture body\n%%EOF\n";
            dr::write_file(original, pdf);
            dr::write_file(root / "fake.pdf", "PK not a pdf");
            dr::Library library(root / "pdf");
            rejects([&] { library.import_book(root / "fake.pdf"); }, "a file without the PDF header is rejected");
            auto book = library.import_book(original);
            const auto id = book["id"].get<std::string>();
            const auto dir = root / "pdf" / "books" / id;
            require(book["format"] == "PDF" && book["title"] == "Lantern Notes" && book["pdfIndexed"] == false &&
                        dr::read_file(dir / "book.pdf") == pdf && dr::read_file(original) == pdf,
                    "PDF import copies the file, titles it by its name and leaves the original untouched");
            require(library.import_book(original)["id"] == id, "the same PDF imports once");
            rejects([&] { library.save_pdf_text(id, 0, dr::Json::array({std::string("\xff\xfe")})); }, "page text must be UTF-8");
            rejects([&] { library.save_pdf_text(id, dr::pdf_max_pages, dr::Json::array({"x"})); }, "page numbers are bounded");
            library.save_pdf_text(id, 0, dr::Json::array({"清晨的第一页 alpha", "灯笼出现在第二页"}));
            // Page 3's batch was lost: it reads as an empty page instead of failing the book.
            const std::string jpeg = "data:image/jpeg;base64,/9j/4AAQSkZJRgABAQ==";
            book = library.save_pdf_index(id, {{"pages", 3}, {"author", " Fixture\nWriter "}, {"embeddedTitle", "灯下札记"},
                                               {"toc", dr::Json::array({{{"title", "开篇"}, {"page", 0}, {"depth", 0}},
                                                                         {{"title", "灯笼"}, {"page", 1}, {"depth", 1}},
                                                                         {{"title", "越界"}, {"page", 7}, {"depth", 0}}})},
                                               {"cover", jpeg}, {"scanned", false}});
            require(book["pdfIndexed"] == true && book["chapters"].size() == 3 && book["chapters"][2]["href"] == "page-3" &&
                        book["chapters"][1]["title"] == "第 2 页" && book["title"] == "灯下札记" &&
                        book["author"] == "Fixture Writer" && book["warnings"].empty(),
                    "pages become chapters; the PDF's Info title and author replace the file name's, as in calibre");
            require(dr::pdf_name_metadata("灯下札记 - 林某") == std::pair<std::string, std::string>{"灯下札记", "林某"} &&
                        dr::pdf_name_metadata("A - B - C_D") == std::pair<std::string, std::string>{"A - B", "C D"} &&
                        dr::pdf_name_metadata("世事无常 (斯蒂芬·金)").second.empty() &&
                        dr::pdf_name_metadata(" - 只有作者").first == "- 只有作者",
                    "file names read with calibre's default title - author pattern");
            require(book["toc"].size() == 2 && book["toc"][1]["href"] == "page-2" && book["toc"][1]["depth"] == 1,
                    "the outline keeps entries that point at a page");
            require(book["cover"] == "cover.jpg" && dr::read_file(dir / "content" / "cover.jpg").starts_with("\xff\xd8\xff\xe0"),
                    "the first-page cover is stored as an image file");
            const auto found = library.search(id, "灯笼");
            require(found.size() == 1 && found[0]["chapter"] == 1, "native search reads the page text");
            require(library.chapter_lengths(id).size() == 3, "every page has a length");
            const auto files = library.agent_book_files(id);
            require(files.size() == 4 && files[2].second.find("灯笼") != std::string::npos, "AI book search gets the page text");
            // Annotations: chapter = page, href = "page-N", offsets in the page's text-layer text.
            library.save_annotation(id, {{"chapter", 0}, {"href", "page-1"}, {"start", 0}, {"end", 3}, {"quote", "清晨的"},
                                         {"prefix", ""}, {"suffix", "第一页"}, {"note", ""}, {"color", "#fbf3db"}, {"style", "highlight"}});
            library.save_annotation(id, {{"chapter", 1}, {"href", "page-2"}, {"start", 0}, {"end", 2}, {"quote", "灯笼"},
                                         {"prefix", ""}, {"suffix", "出现"}, {"note", "第二页的笔记"}, {"color", "#ddedea"}, {"style", "underline"}});
            library.save_annotation(id, {{"chapter", 2}, {"href", "page-3"}, {"start", 0}, {"end", 1}, {"quote", "x"},
                                         {"prefix", ""}, {"suffix", ""}, {"note", "空白页上的笔记"}, {"color", "#ddedea"}, {"style", "note"}});
            rejects([&] { library.save_annotation(id, {{"chapter", 1}, {"href", "page-1"}, {"start", 0}, {"end", 1}, {"quote", "x"},
                                                       {"prefix", ""}, {"suffix", ""}, {"note", ""}, {"color", "#ddedea"}, {"style", "highlight"}}); },
                    "a PDF annotation's href must name its page");
            const auto markdown = library.export_notes_markdown(id);
            const auto opening = markdown.find("## 开篇"), lantern = markdown.find("## 灯笼");
            require(opening != std::string::npos && lantern != std::string::npos && opening < lantern &&
                        markdown.find("清晨的") > opening && markdown.find("清晨的") < lantern &&
                        markdown.find("第二页的笔记") > lantern && markdown.find("第 2 页") != std::string::npos &&
                        markdown.find("空白页上的笔记") > lantern && markdown.find("第 3 页") != std::string::npos &&
                        markdown.find("## 第") == std::string::npos,
                    "PDF notes are grouped by outline section and cite their pages");
            const auto backup = library.export_notes(id);
            for (const auto &note : library.annotations(id)) library.remove_annotation(id, note["id"]);
            const auto restored = library.import_notes(id, backup);
            require(restored["imported"] == 3 && library.annotations(id).size() == 3, "PDF notes back up and restore");
            library.save_position(id, {{"chapter", 1}, {"ratio", 0.5}});
            book = library.save_pdf_index(id, {{"pages", 3}, {"scanned", true}});
            require(book["position"]["chapter"] == 1 && book["toc"].size() == 3 && book["warnings"].size() == 1,
                    "indexing again keeps the reading position; without an outline every page is listed");
            // The per-book page sheet: validated, normalised and kept with the book, beside its position.
            require(!book.contains("pdfSheet"), "a PDF has no sheet setting until one is chosen (the reader's default applies)");
            book = library.save_pdf_sheet(id, {{"enabled", true}, {"size", {{"width", 595}, {"height", 897.004}}}, {"color", "#FFF8E7"}});
            require(book["pdfSheet"]["size"]["width"] == 595 && book["pdfSheet"]["size"]["height"] == 897 &&
                        book["pdfSheet"]["color"] == "#fff8e7" && book["pdfSheet"]["enabled"] == true,
                    "a chosen sheet size and fill colour are saved");
            book = library.save_pdf_sheet(id, {{"enabled", false}, {"size", nullptr}});
            require(library.get(id)["pdfSheet"] == dr::Json({{"enabled", false}, {"size", nullptr}, {"color", "#ffffff"}}) &&
                        library.get(id)["position"]["chapter"] == 1 && library.annotations(id).size() == 3,
                    "turning the sheet off keeps the largest-page default and white, and leaves position and notes alone");
            rejects([&] { library.save_pdf_sheet(id, {{"enabled", "yes"}}); }, "the switch is a boolean");
            rejects([&] { library.save_pdf_sheet(id, {{"enabled", true}, {"size", {{"width", 10}, {"height", 800}}}}); }, "sheet sizes are bounded");
            rejects([&] { library.save_pdf_sheet(id, {{"enabled", true}, {"color", "red"}}); }, "the fill is a #rrggbb colour");
            std::string extension;
            rejects([&] { dr::decode_image_data_url("data:image/gif;base64,AAAA", extension, 1024); }, "only JPEG, PNG and WebP covers");
            rejects([&] { dr::decode_image_data_url("data:image/png;base64,A=AA", extension, 1024); }, "padding only at the end");
            require(dr::decode_image_data_url("data:image/png;base64,aGk=", extension, 1024) == "hi" && extension == ".png",
                    "base64 cover data decodes");
            rejects([&] { library.save_pdf_text("../escape", 0, dr::Json::array()); }, "book ids are validated");
        }
        auto bad = root / "bad.epub";
        zip(bad, {{"../outside.txt", "escape"}});
        {
            dr::Library invalid_archive_library(root / "invalid-archive");
            rejects([&] { invalid_archive_library.import_book(bad); }, "zip traversal");
        }
        require(!dr::fs::exists(root / "outside.txt"), "no extraction escape");
        auto huge = root / "huge.epub";
        zip(huge, {{"huge.txt", std::string(5000, 'z')}});
        rejects([&] { dr::import_epub(huge, root / "limited", {1024, 2048, 100}); }, "expansion limit");
        agent_checks();
        dr::fs::remove_all(root);
        std::cout << "All EPUB, DOM split, URI, link, persistence, annotations, settings and archive checks passed.\n";
        return 0;
    }
    catch (const std::exception &e)
    {
        std::cerr << e.what() << "\nFixtures: " << dr::utf8(root) << '\n';
        return 1;
    }
}
