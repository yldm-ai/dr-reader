#pragma once
#include "dr/library.h"
#include "dr/window.h"
#include "webview.h"
#include "agent_runner.h"
#include <condition_variable>
#include <queue>
#include <thread>
namespace dr
{
class Application
{
  public:
    Application(fs::path root, fs::path assets, std::vector<fs::path> files, std::string shell);
    ~Application();
    int run(HINSTANCE instance);

  private:
    void receive(const Json &request, std::vector<fs::path> dropped);
    void enqueue(std::function<void()> work);
    void worker(std::stop_token stop);
    std::vector<fs::path> pick_books();
    fs::path pick_notes_path(const std::string &title, bool &markdown);
    fs::path pick_notes_import_path();
    fs::path pick_library_folder(const fs::path &current);
    void apply_settings(const Json &settings);
    void send_caption();
    void update_title();
    void release_cursor();
    bool receive_agent(const Json &id, const std::string &method, const Json &params);
    void list_agent_models(AgentRunner &runner, const AgentExecutable &agent, const Json &id);
    void start_agent(const std::function<AgentRunner &()> &runner, const Json &id, const std::string &request,
                     const AgentExecutable &agent, const std::string &model, const std::string &effort,
                     const std::string &prompt, const AgentTools &tools, const std::string &book);
    // Finding agent CLIs walks PATH, which can name a slow or offline drive. It runs on its own
    // thread so it neither blocks the window nor waits behind imports on the worker queue.
    void lookup(std::function<void()> work);
    void lookup_worker(std::stop_token stop);
    Window window_;
    WebView webview_;
    Library library_;
    fs::path assets_;
    std::vector<fs::path> initial_files_;
    std::string shell_override_;
    bool page_ready_ = false;
    HCURSOR cursor_hold_ = nullptr;
    UINT32 cursor_hold_id_ = 0;
    bool cursor_releasing_ = false;
    bool cursor_released_up_ = false;
    POINT cursor_release_point_{};
    // The page cursor last shown, and the debounce that keeps it under a still pointer.
    HCURSOR shown_cursor_ = nullptr;
    UINT32 shown_cursor_id_ = 0;
    bool cursor_settling_ = false;
    unsigned cursor_settle_generation_ = 0;
    POINT last_pointer_{};
    ULONGLONG pointer_moved_at_ = 0;
    Json last_caption_;
    // Window title setting ("app", "book" or "custom") and the open book it may show.
    std::string title_mode_ = "app";
    std::wstring title_text_;
    std::wstring book_title_;
    std::mutex mutex_;
    std::condition_variable_any wake_;
    std::queue<std::function<void()>> queue_;
    std::jthread thread_;
    std::mutex lookup_mutex_;
    std::condition_variable_any lookup_wake_;
    std::queue<std::function<void()>> lookups_;
    std::jthread lookup_thread_{[this](std::stop_token stop) { lookup_worker(stop); }};
    // Declared last, so it is destroyed first: its runs still post to the window while stopping.
    std::unique_ptr<AgentRunner> agents_;
};
} // namespace dr
