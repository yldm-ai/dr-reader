// Runs one reading-assistance question through the app's AgentRunner, for checking a locally
// installed agent CLI end to end.
// Usage: dr-agent <codex|claude|opencode|doubao|workbuddy|pi|custom> [model] [--cancel-after <ms>] < prompt.txt
//        dr-agent <agent> --models
//        --path <exe> uses that executable instead of searching (required for custom)
//        --effort <level> sets the reasoning effort
//        --library <data dir> --book <id> enables book search over that library book
//        --web enables web search
#include "../app/src/agent_runner.h"
#include "dr/library.h"
#include "dr/paths.h"
#include <windows.h>
#include <future>
#include <iostream>
#include <iterator>
#include <string>
int wmain(int argc, wchar_t **argv)
{
    SetConsoleOutputCP(CP_UTF8);
    if (argc < 2)
    {
        std::cerr << "usage: dr-agent <codex|claude|opencode|doubao|workbuddy|pi|custom> [--path <exe>] [model] < prompt\n";
        return 2;
    }
    auto narrow = [](const wchar_t *text) {
        int size = WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0, nullptr, nullptr);
        std::string result(size > 0 ? size - 1 : 0, '\0');
        WideCharToMultiByte(CP_UTF8, 0, text, -1, result.data(), size, nullptr, nullptr);
        return result;
    };
    auto kind = dr::agent_kind(narrow(argv[1]));
    if (!kind)
    {
        std::cerr << "unknown agent\n";
        return 2;
    }
    // --path is taken out of the arguments here; the rest are read below.
    dr::fs::path configured;
    for (int i = 2; i + 1 < argc; ++i)
        if (std::wstring_view(argv[i]) == L"--path")
        {
            configured = argv[i + 1];
            std::copy(argv + i + 2, argv + argc, argv + i);
            argc -= 2;
            break;
        }
    auto agent = dr::AgentRunner::find(*kind, configured);
    if (!agent)
    {
        std::cerr << dr::agent_label(*kind) << " not found\n";
        return 3;
    }
    std::cerr << "using " << dr::utf8(agent->path) << "\n";
    std::promise<int> outcome;
    if (argc > 2 && std::wstring_view(argv[2]) == L"--models")
    {
        dr::AgentRunner runner([](const dr::AgentUpdate &) {});
        auto started = GetTickCount64();
        runner.list_models(*agent, [&](std::vector<dr::AgentModel> models, std::string error) {
            for (auto &model : models)
            {
                std::cout << (model.is_default ? "* " : "  ") << model.id << " | " << model.name << " |";
                for (auto &effort : model.efforts) std::cout << " " << (effort == model.default_effort ? "*" : "") << effort;
                std::cout << "\n";
            }
            if (!error.empty()) std::cout << "[error] " << error << "\n";
            std::cout << "[" << models.size() << " models, " << GetTickCount64() - started << " ms]\n";
            outcome.set_value(error.empty() ? 0 : 1);
        });
        return outcome.get_future().get();
    }
    std::string prompt(std::istreambuf_iterator<char>(std::cin), {});
    dr::AgentRunner runner([&](const dr::AgentUpdate &update) {
        switch (update.type)
        {
        case dr::AgentUpdate::Type::Text: std::cout << update.text << std::flush; break;
        case dr::AgentUpdate::Type::Status: std::cerr << "[status] " << update.text << "\n"; break;
        case dr::AgentUpdate::Type::Done: std::cout << "\n[done]\n"; outcome.set_value(0); break;
        case dr::AgentUpdate::Type::Error: std::cout << "\n[error] " << update.text << "\n"; outcome.set_value(1); break;
        }
    });
    std::string model, effort, book;
    dr::fs::path library;
    dr::AgentTools tools;
    unsigned long cancel_after = 0;
    for (int i = 2; i < argc; ++i)
        if (std::wstring_view(argv[i]) == L"--cancel-after" && i + 1 < argc) cancel_after = std::stoul(argv[++i]);
        else if (std::wstring_view(argv[i]) == L"--effort" && i + 1 < argc) effort = narrow(argv[++i]);
        else if (std::wstring_view(argv[i]) == L"--library" && i + 1 < argc) library = argv[++i];
        else if (std::wstring_view(argv[i]) == L"--book" && i + 1 < argc) book = narrow(argv[++i]);
        else if (std::wstring_view(argv[i]) == L"--web") tools.web = true;
        else model = narrow(argv[i]);
    std::vector<dr::AgentFile> files;
    if (!book.empty())
    {
        // Book search over a library book, as AI 问书 does with the setting or /全书.
        tools.book = true;
        for (auto &[path, content] : dr::Library(library).agent_book_files(book)) files.push_back({path, std::move(content)});
        std::cerr << "book files: " << files.size() << "\n";
    }
    runner.start("cli", *agent, model, effort, prompt, tools, std::move(files));
    if (cancel_after)
    {
        Sleep(cancel_after);
        runner.cancel("cli");
    }
    return outcome.get_future().get();
}
