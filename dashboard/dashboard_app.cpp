#include "dashboard/dashboard_app.hpp"
#include "common/logger.hpp"
#include "common/sha256.hpp"

#define GL_SILENCE_DEPRECATION
#include <SDL.h>
#if defined(__APPLE__)
#include <OpenGL/gl3.h>
#elif defined(_WIN32)
#include <windows.h>
#include <GL/gl.h>
#else
#include <GL/gl.h>
#endif

#include "imgui.h"
#include "imgui_impl_opengl3.h"
#include "imgui_impl_sdl2.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <random>
#include <sstream>

namespace aifts {

namespace {

// Modern dark slate palette colors
const ImVec4 kColBg         = ImVec4(0.06f, 0.075f, 0.105f, 1.0f);
const ImVec4 kColCard       = ImVec4(0.095f, 0.118f, 0.160f, 1.0f);
const ImVec4 kColCyan       = ImVec4(0.22f, 0.74f, 0.97f, 1.0f);
const ImVec4 kColEmerald    = ImVec4(0.06f, 0.73f, 0.51f, 1.0f);
const ImVec4 kColAmber      = ImVec4(0.96f, 0.62f, 0.04f, 1.0f);
const ImVec4 kColRose       = ImVec4(0.96f, 0.25f, 0.37f, 1.0f);
const ImVec4 kColMuted      = ImVec4(0.58f, 0.64f, 0.73f, 1.0f);

void applyDarkTheme() {
    ImGui::StyleColorsDark();
    ImGuiStyle& s = ImGui::GetStyle();
    s.WindowRounding = 8.0f;
    s.ChildRounding = 8.0f;
    s.FrameRounding = 6.0f;
    s.PopupRounding = 6.0f;
    s.ScrollbarRounding = 6.0f;
    s.GrabRounding = 6.0f;
    s.TabRounding = 6.0f;
    s.WindowPadding = ImVec2(12.0f, 10.0f);
    s.FramePadding = ImVec2(8.0f, 5.0f);
    s.ItemSpacing = ImVec2(8.0f, 6.0f);

    ImVec4* c = s.Colors;
    c[ImGuiCol_WindowBg]        = kColBg;
    c[ImGuiCol_ChildBg]         = kColCard;
    c[ImGuiCol_PopupBg]         = ImVec4(0.09f, 0.11f, 0.15f, 0.98f);
    c[ImGuiCol_Border]          = ImVec4(0.18f, 0.23f, 0.31f, 1.0f);
    c[ImGuiCol_FrameBg]         = ImVec4(0.13f, 0.16f, 0.22f, 1.0f);
    c[ImGuiCol_FrameBgHovered]  = ImVec4(0.18f, 0.22f, 0.30f, 1.0f);
    c[ImGuiCol_FrameBgActive]   = ImVec4(0.22f, 0.28f, 0.37f, 1.0f);
    c[ImGuiCol_TitleBg]         = ImVec4(0.08f, 0.10f, 0.14f, 1.0f);
    c[ImGuiCol_TitleBgActive]   = ImVec4(0.10f, 0.13f, 0.18f, 1.0f);
    c[ImGuiCol_Button]          = ImVec4(0.16f, 0.29f, 0.44f, 1.0f);
    c[ImGuiCol_ButtonHovered]   = ImVec4(0.21f, 0.40f, 0.60f, 1.0f);
    c[ImGuiCol_ButtonActive]    = ImVec4(0.14f, 0.50f, 0.72f, 1.0f);
    c[ImGuiCol_Header]          = ImVec4(0.16f, 0.28f, 0.42f, 0.85f);
    c[ImGuiCol_HeaderHovered]   = ImVec4(0.20f, 0.36f, 0.54f, 0.90f);
    c[ImGuiCol_Tab]             = ImVec4(0.12f, 0.15f, 0.21f, 1.0f);
    c[ImGuiCol_TabHovered]      = ImVec4(0.20f, 0.36f, 0.54f, 1.0f);
    c[ImGuiCol_TabSelected]     = ImVec4(0.16f, 0.44f, 0.64f, 1.0f);
    c[ImGuiCol_PlotHistogram]   = kColCyan;
    c[ImGuiCol_PlotLines]       = kColCyan;
    c[ImGuiCol_CheckMark]       = kColCyan;
    c[ImGuiCol_SliderGrab]      = kColCyan;
}

ImVec4 qualityColor(NetworkQuality q) {
    switch (q) {
        case NetworkQuality::EXCELLENT: return kColEmerald;
        case NetworkQuality::GOOD:      return kColCyan;
        case NetworkQuality::FAIR:      return kColAmber;
        case NetworkQuality::POOR:      return ImVec4(0.98f, 0.45f, 0.09f, 1.0f);
        case NetworkQuality::CRITICAL:  return kColRose;
        default:                        return kColMuted;
    }
}

void drawBadge(const char* label, const ImVec4& color) {
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(color.x, color.y, color.z, 0.18f));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(color.x, color.y, color.z, 0.25f));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(color.x, color.y, color.z, 0.25f));
    ImGui::PushStyleColor(ImGuiCol_Text, color);
    ImGui::SmallButton(label);
    ImGui::PopStyleColor(4);
}

void drawDualLineChart(
    const char* title,
    const char* unit,
    const std::vector<float>& series1,
    const char* label1,
    ImU32 color1,
    const std::vector<float>& series2,
    const char* label2,
    ImU32 color2,
    float height) {
    ImGui::Text("%s", title);
    ImGui::SameLine();
    ImGui::TextColored(kColMuted, "(%s)", label1);
    if (!series2.empty() && label2) {
        ImGui::SameLine();
        ImGui::TextColored(kColAmber, "/ %s", label2);
    }

    ImVec2 avail = ImGui::GetContentRegionAvail();
    float width = std::max(120.0f, avail.x);
    ImVec2 pos = ImGui::GetCursorScreenPos();
    ImVec2 size(width, height);
    ImGui::InvisibleButton(title, size);

    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(pos, ImVec2(pos.x + size.x, pos.y + size.y), IM_COL32(18, 22, 31, 255), 6.0f);
    dl->AddRect(pos, ImVec2(pos.x + size.x, pos.y + size.y), IM_COL32(45, 56, 74, 255), 6.0f);

    float max_val = 1.0f;
    for (float v : series1) max_val = std::max(max_val, v);
    for (float v : series2) max_val = std::max(max_val, v);
    max_val *= 1.15f;

    // Horizontal reference grid lines
    for (int g = 1; g <= 3; ++g) {
        float y = pos.y + size.y * (1.0f - static_cast<float>(g) / 4.0f);
        dl->AddLine(ImVec2(pos.x + 4, y), ImVec2(pos.x + size.x - 4, y), IM_COL32(36, 45, 60, 180));
    }

    auto plotSeries = [&](const std::vector<float>& vals, ImU32 col, bool fill) {
        if (vals.size() < 2) return;
        float pad = 8.0f;
        float inner_w = size.x - 2.0f * pad;
        float inner_h = size.y - 2.0f * pad;
        for (size_t i = 1; i < vals.size(); ++i) {
            float x0 = pos.x + pad + (static_cast<float>(i - 1) / static_cast<float>(vals.size() - 1)) * inner_w;
            float x1 = pos.x + pad + (static_cast<float>(i) / static_cast<float>(vals.size() - 1)) * inner_w;
            float y0 = pos.y + pad + inner_h * (1.0f - std::clamp(vals[i - 1] / max_val, 0.0f, 1.0f));
            float y1 = pos.y + pad + inner_h * (1.0f - std::clamp(vals[i] / max_val, 0.0f, 1.0f));
            if (fill) {
                ImU32 fill_col = (col & 0x00FFFFFFu) | 0x28000000u;
                dl->AddQuadFilled(ImVec2(x0, y0), ImVec2(x1, y1),
                                  ImVec2(x1, pos.y + size.y - pad), ImVec2(x0, pos.y + size.y - pad), fill_col);
            }
            dl->AddLine(ImVec2(x0, y0), ImVec2(x1, y1), col, 2.0f);
        }
    };

    plotSeries(series1, color1, true);
    if (!series2.empty()) {
        plotSeries(series2, color2, false);
    }

    char top_lbl[64];
    std::snprintf(top_lbl, sizeof(top_lbl), "Max: %.2f %s", max_val / 1.15f, unit);
    dl->AddText(ImVec2(pos.x + 8, pos.y + 4), IM_COL32(150, 165, 185, 220), top_lbl);
}

void drawModeBarChart(
    const char* id,
    const char* title,
    const char* unit,
    const float vals[3],
    float height) {
    ImGui::Text("%s (%s)", title, unit);
    ImVec2 avail = ImGui::GetContentRegionAvail();
    float width = std::max(150.0f, avail.x);
    ImVec2 pos = ImGui::GetCursorScreenPos();
    ImVec2 size(width, height);
    ImGui::InvisibleButton(id, size);

    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(pos, ImVec2(pos.x + size.x, pos.y + size.y), IM_COL32(18, 22, 31, 255), 6.0f);
    dl->AddRect(pos, ImVec2(pos.x + size.x, pos.y + size.y), IM_COL32(45, 56, 74, 255), 6.0f);

    float max_v = std::max({1.0f, vals[0], vals[1], vals[2]}) * 1.2f;
    const char* labels[3] = {"TCP", "UDP", "Adaptive"};
    const ImU32 colors[3] = {
        IM_COL32(56, 189, 248, 230),
        IM_COL32(245, 158, 11, 230),
        IM_COL32(16, 185, 129, 230)
    };

    float col_w = (size.x - 40.0f) / 3.0f;
    float bar_w = std::min(56.0f, col_w * 0.55f);
    float base_y = pos.y + size.y - 24.0f;
    float max_h = size.y - 44.0f;

    for (int i = 0; i < 3; ++i) {
        float cx = pos.x + 20.0f + col_w * (static_cast<float>(i) + 0.5f);
        float h = (vals[i] / max_v) * max_h;
        dl->AddRectFilled(ImVec2(cx - bar_w * 0.5f, base_y - h),
                          ImVec2(cx + bar_w * 0.5f, base_y), colors[i], 4.0f);

        char vbuf[32];
        std::snprintf(vbuf, sizeof(vbuf), "%.2f", vals[i]);
        dl->AddText(ImVec2(cx - 18.0f, base_y - h - 16.0f), IM_COL32(226, 232, 240, 255), vbuf);
        dl->AddText(ImVec2(cx - 18.0f, base_y + 4.0f), IM_COL32(170, 182, 198, 255), labels[i]);
    }
}

void writeBenchmarkTempPayload(const std::string& path, size_t bytes) {
    std::filesystem::create_directories(std::filesystem::path(path).parent_path());
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    std::mt19937 rng(20261128u);
    std::vector<uint8_t> buf(65536);
    size_t rem = bytes;
    while (rem > 0) {
        size_t n = std::min(rem, buf.size());
        for (size_t i = 0; i < n; ++i) buf[i] = static_cast<uint8_t>(rng() & 0xFFu);
        f.write(reinterpret_cast<const char*>(buf.data()), static_cast<std::streamsize>(n));
        rem -= n;
    }
}

} // namespace

DashboardApp::DashboardApp() {
    client_ = std::make_unique<TransferClient>(cfg_);
    browser_current_dir_ = std::filesystem::current_path().string();
    scanBrowserDirectory(browser_current_dir_);
}

DashboardApp::~DashboardApp() {
    cancel_requested_.store(true);
    joinWorker();
    if (client_) client_->disconnect();
    if (local_server_) local_server_->stop();
}

void DashboardApp::joinWorker() {
    if (worker_thread_.joinable()) {
        worker_thread_.join();
    }
}

int DashboardApp::run(int max_frames) {
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_TIMER) != 0) {
        AIFTS_LOG_ERROR("Dashboard", std::string("SDL_Init failed: ") + SDL_GetError());
        return 1;
    }

#if defined(__APPLE__)
    const char* glsl_version = "#version 150";
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_FLAGS, SDL_GL_CONTEXT_FORWARD_COMPATIBLE_FLAG);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 2);
#else
    const char* glsl_version = "#version 130";
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_FLAGS, 0);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0);
#endif

    SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
    SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 24);
    SDL_GL_SetAttribute(SDL_GL_STENCIL_SIZE, 8);

    SDL_WindowFlags win_flags = static_cast<SDL_WindowFlags>(
        SDL_WINDOW_OPENGL | SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI);
    SDL_Window* window = SDL_CreateWindow(
        "AIFTS - Adaptive Intelligent File Transfer System",
        SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
        1480, 920, win_flags);
    if (!window) {
        AIFTS_LOG_ERROR("Dashboard", std::string("SDL_CreateWindow failed: ") + SDL_GetError());
        SDL_Quit();
        return 1;
    }

    SDL_GLContext gl_ctx = SDL_GL_CreateContext(window);
    SDL_GL_MakeCurrent(window, gl_ctx);
    SDL_GL_SetSwapInterval(1);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    applyDarkTheme();

    ImGui_ImplSDL2_InitForOpenGL(window, gl_ctx);
    ImGui_ImplOpenGL3_Init(glsl_version);

    bool running = true;
    int frame_count = 0;
    while (running) {
        SDL_Event ev;
        while (SDL_PollEvent(&ev)) {
            ImGui_ImplSDL2_ProcessEvent(&ev);
            if (ev.type == SDL_QUIT) running = false;
            if (ev.type == SDL_WINDOWEVENT &&
                ev.window.event == SDL_WINDOWEVENT_CLOSE &&
                ev.window.windowID == SDL_GetWindowID(window)) {
                running = false;
            }
        }

        ImGui_ImplOpenGL3_NewFrame();
        ImGui_ImplSDL2_NewFrame();
        ImGui::NewFrame();

        renderFrame();

        ImGui::Render();
        int disp_w = 0, disp_h = 0;
        SDL_GL_GetDrawableSize(window, &disp_w, &disp_h);
        glViewport(0, 0, disp_w, disp_h);
        glClearColor(0.06f, 0.075f, 0.105f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
        SDL_GL_SwapWindow(window);

        frame_count++;
        if (max_frames > 0 && frame_count >= max_frames) {
            running = false;
        }
    }

    cancel_requested_.store(true);
    joinWorker();

    ImGui_ImplOpenGL3_Shutdown();
    ImGui_ImplSDL2_Shutdown();
    ImGui::DestroyContext();
    SDL_GL_DeleteContext(gl_ctx);
    SDL_DestroyWindow(window);
    SDL_Quit();
    return 0;
}

void DashboardApp::renderFrame() {
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(vp->WorkPos);
    ImGui::SetNextWindowSize(vp->WorkSize);
    ImGuiWindowFlags root_flags = ImGuiWindowFlags_NoDecoration |
                                  ImGuiWindowFlags_NoMove |
                                  ImGuiWindowFlags_NoResize |
                                  ImGuiWindowFlags_NoSavedSettings;

    ImGui::Begin("AIFTS_ROOT", nullptr, root_flags);
    renderTopBar();
    ImGui::Spacing();

    float body_h = ImGui::GetContentRegionAvail().y;
    float col_w = (ImGui::GetContentRegionAvail().x - 10.0f) * 0.5f;

    // Left column: File Transfer + Adaptive Engine
    ImGui::BeginChild("LeftColumn", ImVec2(col_w, body_h), false);
    if (ImGui::BeginTabBar("LeftTabs")) {
        if (ImGui::BeginTabItem("File Transfer & Adaptive Control")) {
            float avail_y = ImGui::GetContentRegionAvail().y;
            ImGui::BeginChild("TransferCard", ImVec2(0, avail_y * 0.52f), true);
            renderTransferPanel();
            ImGui::EndChild();
            ImGui::Spacing();
            ImGui::BeginChild("AdaptiveCard", ImVec2(0, 0), true);
            renderAdaptivePanel();
            ImGui::EndChild();
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("System Logs")) {
            ImGui::BeginChild("LogsCard", ImVec2(0, 0), true);
            renderLogsPanel();
            ImGui::EndChild();
            ImGui::EndTabItem();
        }
        ImGui::EndTabBar();
    }
    ImGui::EndChild();

    ImGui::SameLine();

    // Right column: Real-Time Network Monitor + Performance Comparison
    ImGui::BeginChild("RightColumn", ImVec2(0, body_h), false);
    float avail_r = ImGui::GetContentRegionAvail().y;
    ImGui::BeginChild("NetMonCard", ImVec2(0, avail_r * 0.50f), true);
    renderNetworkMonitorPanel();
    ImGui::EndChild();
    ImGui::Spacing();
    ImGui::BeginChild("PerfCard", ImVec2(0, 0), true);
    renderAnalyticsPanel();
    ImGui::EndChild();
    ImGui::EndChild();

    renderFileBrowserModal();
    ImGui::End();
}

void DashboardApp::renderTopBar() {
    ImGui::BeginChild("TopBar", ImVec2(0, 92), true);

    const bool srv_running = local_server_ && local_server_->isRunning();
    const bool cli_connected = client_ && client_->isTcpConnected();
    const NetworkSnapshot snap = client_ ? client_->latestNetworkSnapshot() : NetworkSnapshot{};

    // Row 1: Title + Status Pills + Embedded Local Server Controls
    ImGui::TextColored(kColCyan, "AIFTS");
    ImGui::SameLine();
    ImGui::Text("Adaptive Intelligent File Transfer Dashboard");

    ImGui::SameLine(0, 20);
    drawBadge(srv_running ? "LOCAL SERVER: ONLINE" : "LOCAL SERVER: STOPPED",
              srv_running ? kColEmerald : kColMuted);
    ImGui::SameLine();
    drawBadge(cli_connected ? "CLIENT: CONNECTED" : "CLIENT: DISCONNECTED",
              cli_connected ? kColEmerald : kColRose);
    ImGui::SameLine();
    std::string q_lbl = std::string("NET: ") + toString(snap.quality);
    drawBadge(q_lbl.c_str(), qualityColor(snap.quality));

    auto latest_dec = client_->adaptiveEngine().latestDecision();
    TransportProtocol shown_proto = cli_connected ? latest_dec.selected_protocol : TransportProtocol::TCP;
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        if (has_transfer_) shown_proto = live_progress_.active_protocol;
    }
    ImGui::SameLine();
    std::string p_lbl = std::string("PROTO: ") + toString(shown_proto);
    drawBadge(p_lbl.c_str(), shown_proto == TransportProtocol::UDP ? kColAmber : kColCyan);

    // Row 2: Client Connection + Local Server Quick Toggle
    ImGui::Separator();
    ImGui::PushItemWidth(130);
    ImGui::InputText("Host##srv", server_host_, sizeof(server_host_));
    ImGui::PopItemWidth();
    ImGui::SameLine();
    ImGui::PushItemWidth(78);
    ImGui::InputInt("TCP##cport", &server_tcp_port_, 0, 0);
    ImGui::SameLine();
    ImGui::InputInt("UDP(0=auto)##uport", &server_udp_port_, 0, 0);
    ImGui::PopItemWidth();
    ImGui::SameLine();

    if (!cli_connected) {
        if (ImGui::Button("Connect Client") && !worker_busy_.load()) {
            cfg_.tcp_chunk_size = static_cast<uint32_t>(std::max(1024, tcp_chunk_kb_ * 1024));
            cfg_.udp_payload_size = static_cast<uint32_t>(std::clamp(udp_payload_bytes_, 256, 8192));
            cfg_.adaptive_segment_bytes = static_cast<uint32_t>(std::max(65536, adaptive_seg_kb_ * 1024));
            client_->config() = cfg_;
            Status st = client_->connect(
                server_host_,
                static_cast<uint16_t>(server_tcp_port_),
                static_cast<uint16_t>(std::max(0, server_udp_port_)));
            {
                std::lock_guard<std::mutex> lk(state_mutex_);
                if (st) {
                    status_banner_ = "Connected to " + std::string(server_host_) +
                                     " (TCP:" + std::to_string(server_tcp_port_) +
                                     ", UDP:" + std::to_string(client_->serverUdpPort()) + ")";
                    status_is_error_ = false;
                } else {
                    status_banner_ = "Connection failed: " + st.message;
                    status_is_error_ = true;
                }
            }
            if (st) refreshRemoteFiles();
        }
    } else {
        if (ImGui::Button("Disconnect") && !worker_busy_.load()) {
            client_->disconnect();
            std::lock_guard<std::mutex> lk(state_mutex_);
            status_banner_ = "Client disconnected.";
            status_is_error_ = false;
        }
    }

    ImGui::SameLine(0, 24);
    if (!srv_running) {
        if (ImGui::Button("Start Local Server")) {
            ServerConfig scfg;
            scfg.bind_ip = "0.0.0.0";
            scfg.tcp_port = static_cast<uint16_t>(local_srv_tcp_port_);
            scfg.udp_port = static_cast<uint16_t>(local_srv_udp_port_);
            scfg.storage_dir = local_srv_storage_;
            local_server_ = std::make_unique<TransferServer>(scfg);
            Status st = local_server_->start();
            std::lock_guard<std::mutex> lk(state_mutex_);
            if (st) {
                server_tcp_port_ = local_server_->tcpPort();
                status_banner_ = "Local server started on TCP:" +
                                 std::to_string(local_server_->tcpPort()) +
                                 " UDP:" + std::to_string(local_server_->udpPort());
                status_is_error_ = false;
            } else {
                local_server_.reset();
                status_banner_ = "Failed to start local server: " + st.message;
                status_is_error_ = true;
            }
        }
    } else {
        if (ImGui::Button("Stop Local Server")) {
            local_server_->stop();
            local_server_.reset();
            std::lock_guard<std::mutex> lk(state_mutex_);
            status_banner_ = "Local server stopped.";
            status_is_error_ = false;
        } else {
            ImGui::SameLine();
            ImGui::TextColored(kColMuted, "(Clients:%zu)", local_server_->activeTcpClients());
        }
    }

    ImGui::SameLine(0, 16);
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        ImGui::TextColored(status_is_error_ ? kColRose : kColMuted, "%s", status_banner_.c_str());
    }

    ImGui::EndChild();
}

void DashboardApp::renderTransferPanel() {
    ImGui::TextColored(kColCyan, "FILE TRANSFER CONTROL");
    ImGui::Separator();

    const char* modes[] = {"TCP Only", "UDP Only", "Adaptive (Dynamic TCP/UDP)"};
    ImGui::PushItemWidth(220);
    ImGui::Combo("Transfer Mode", &selected_mode_idx_, modes, 3);
    ImGui::PopItemWidth();

    ImGui::SameLine();
    ImGui::PushItemWidth(90);
    if (ImGui::InputInt("TCP Chunk(KiB)", &tcp_chunk_kb_, 0, 0)) {
        tcp_chunk_kb_ = std::clamp(tcp_chunk_kb_, 4, 512);
        client_->config().tcp_chunk_size = static_cast<uint32_t>(tcp_chunk_kb_ * 1024);
    }
    ImGui::SameLine();
    if (ImGui::InputInt("UDP Pkt(B)", &udp_payload_bytes_, 0, 0)) {
        udp_payload_bytes_ = std::clamp(udp_payload_bytes_, 256, 8192);
        client_->config().udp_payload_size = static_cast<uint32_t>(udp_payload_bytes_);
    }
    ImGui::PopItemWidth();

    ImGui::Spacing();
    // Upload controls
    ImGui::PushItemWidth(-185);
    ImGui::InputText("Upload File", upload_path_, sizeof(upload_path_));
    ImGui::PopItemWidth();
    ImGui::SameLine();
    if (ImGui::Button("Browse...")) {
        open_file_browser_ = true;
    }
    ImGui::SameLine();
    const bool busy = worker_busy_.load();
    const bool connected = client_->isTcpConnected();
    ImGui::BeginDisabled(busy || !connected || std::strlen(upload_path_) == 0);
    if (ImGui::Button("Upload")) {
        startAsyncUpload();
    }
    ImGui::EndDisabled();

    // Download controls
    ImGui::PushItemWidth(-185);
    ImGui::InputText("Download Dir", download_dest_dir_, sizeof(download_dest_dir_));
    ImGui::PopItemWidth();
    ImGui::SameLine();
    ImGui::BeginDisabled(busy || !connected);
    if (ImGui::Button("Refresh Files")) {
        refreshRemoteFiles();
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    bool has_sel = false;
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        has_sel = (selected_remote_idx_ >= 0 &&
                   selected_remote_idx_ < static_cast<int>(remote_files_.size()));
    }
    ImGui::BeginDisabled(busy || !connected || !has_sel);
    if (ImGui::Button("Download")) {
        startAsyncDownload();
    }
    ImGui::EndDisabled();

    // Remote files mini-table
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        if (ImGui::BeginTable("RemoteFilesTable", 2,
                              ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY,
                              ImVec2(0, 75))) {
            ImGui::TableSetupColumn("Server File", ImGuiTableColumnFlags_WidthStretch);
            ImGui::TableSetupColumn("Size", ImGuiTableColumnFlags_WidthFixed, 90.0f);
            ImGui::TableHeadersRow();
            for (int i = 0; i < static_cast<int>(remote_files_.size()); ++i) {
                ImGui::TableNextRow();
                ImGui::TableSetColumnIndex(0);
                bool sel = (selected_remote_idx_ == i);
                if (ImGui::Selectable(remote_files_[i].filename.c_str(), sel,
                                      ImGuiSelectableFlags_SpanAllColumns)) {
                    selected_remote_idx_ = i;
                }
                ImGui::TableSetColumnIndex(1);
                ImGui::Text("%s", formatBytes(remote_files_[i].file_size).c_str());
            }
            ImGui::EndTable();
        }
    }

    // Active progress display
    ImGui::Spacing();
    TransferProgress prog;
    bool show_prog = false;
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        prog = live_progress_;
        show_prog = has_transfer_;
    }

    if (show_prog) {
        ImGui::Text("File: %s (%s)  |  State: %s  |  Protocol: %s  |  Switches: %u",
                    prog.filename.c_str(),
                    formatBytes(prog.file_size).c_str(),
                    toString(prog.state),
                    toString(prog.active_protocol),
                    prog.protocol_switches);

        float ratio = static_cast<float>(prog.completionRatio());
        char overlay[64];
        std::snprintf(overlay, sizeof(overlay), "%.1f%% (%s / %s)",
                      ratio * 100.0f,
                      formatBytes(prog.bytes_transferred).c_str(),
                      formatBytes(prog.file_size).c_str());
        ImGui::ProgressBar(ratio, ImVec2(-90, 20), overlay);
        ImGui::SameLine();
        ImGui::BeginDisabled(!busy);
        if (ImGui::Button("Cancel", ImVec2(-1, 20))) {
            cancel_requested_.store(true);
        }
        ImGui::EndDisabled();

        ImGui::Text("Speed: %.2f Mbps (Avg: %.2f Mbps)  |  ETA: %.1fs  |  Retx: %llu",
                    prog.current_speed_mbps, prog.avg_speed_mbps, prog.eta_seconds,
                    static_cast<unsigned long long>(prog.retransmissions));
        if (prog.state == TransferState::COMPLETED) {
            ImGui::TextColored(prog.sha256_verified ? kColEmerald : kColRose,
                               "SHA-256: %s (%s)",
                               prog.sha256_verified ? "VERIFIED MATCH" : "MISMATCH",
                               prog.sha256_hex.empty() ? "n/a" : prog.sha256_hex.substr(0, 24).c_str());
        } else if (!prog.error_message.empty()) {
            ImGui::TextColored(kColRose, "Error: %s", prog.error_message.c_str());
        }
    } else {
        ImGui::TextColored(kColMuted, "No active or completed transfer yet.");
    }
}

void DashboardApp::renderAdaptivePanel() {
    ImGui::TextColored(kColCyan, "ADAPTIVE PROTOCOL SELECTION ENGINE");
    ImGui::Separator();

    NetworkSnapshot snap = client_->latestNetworkSnapshot();
    ProtocolScore score = client_->adaptiveEngine().scoreSnapshot(snap);
    auto latest = client_->adaptiveEngine().latestDecision();
    auto history = client_->adaptiveEngine().decisionHistory(50);

    ImGui::Text("Recommended: ");
    ImGui::SameLine();
    drawBadge(toString(score.recommended),
              score.recommended == TransportProtocol::UDP ? kColAmber : kColCyan);
    ImGui::SameLine(0, 16);
    ImGui::Text("Quality: ");
    ImGui::SameLine();
    drawBadge(toString(snap.quality), qualityColor(snap.quality));

    // Score gauges
    ImGui::PushStyleColor(ImGuiCol_PlotHistogram, kColCyan);
    char tcp_ov[32];
    std::snprintf(tcp_ov, sizeof(tcp_ov), "TCP Score: %.1f / 100", score.tcp_score);
    ImGui::ProgressBar(static_cast<float>(score.tcp_score / 100.0), ImVec2(ImGui::GetContentRegionAvail().x * 0.48f, 18), tcp_ov);
    ImGui::PopStyleColor();
    ImGui::SameLine();
    ImGui::PushStyleColor(ImGuiCol_PlotHistogram, kColAmber);
    char udp_ov[32];
    std::snprintf(udp_ov, sizeof(udp_ov), "UDP Score: %.1f / 100", score.udp_score);
    ImGui::ProgressBar(static_cast<float>(score.udp_score / 100.0), ImVec2(-1, 18), udp_ov);
    ImGui::PopStyleColor();

    ImGui::TextWrapped("Selection Reason: %s",
                       latest.reason.empty() ? score.reason.c_str() : latest.reason.c_str());

    if (ImGui::CollapsingHeader("Thresholds & Hysteresis Controls")) {
        bool changed = false;
        ImGui::PushItemWidth(160);
        changed |= ImGui::SliderFloat("High Loss %", &high_loss_pct_, 0.2f, 10.0f, "%.1f%%");
        ImGui::SameLine();
        changed |= ImGui::SliderFloat("High Jitter ms", &high_jitter_ms_, 2.0f, 100.0f, "%.1f ms");
        changed |= ImGui::SliderFloat("High Retx %", &high_retrans_pct_, 0.5f, 15.0f, "%.1f%%");
        ImGui::SameLine();
        changed |= ImGui::SliderFloat("Hysteresis", &hysteresis_margin_, 2.0f, 35.0f, "%.1f pts");
        changed |= ImGui::SliderInt("Cooldown (ms)", &eval_interval_ms_, 200, 5000);
        ImGui::PopItemWidth();
        if (changed) {
            AdaptiveConfig ac = client_->adaptiveEngine().config();
            ac.high_loss_threshold_pct = high_loss_pct_;
            ac.high_jitter_threshold_ms = high_jitter_ms_;
            ac.high_retrans_rate_pct = high_retrans_pct_;
            ac.hysteresis_margin = hysteresis_margin_;
            ac.min_evaluation_interval_ms = static_cast<uint64_t>(eval_interval_ms_);
            client_->adaptiveEngine().setConfig(ac);
        }
    }

    ImGui::Text("Protocol Switching & Decision Log (%zu entries):", history.size());
    if (ImGui::BeginTable("DecisionHistoryTable", 5,
                          ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY,
                          ImVec2(0, 0))) {
        ImGui::TableSetupColumn("Time", ImGuiTableColumnFlags_WidthFixed, 76.0f);
        ImGui::TableSetupColumn("Offset", ImGuiTableColumnFlags_WidthFixed, 70.0f);
        ImGui::TableSetupColumn("Proto", ImGuiTableColumnFlags_WidthFixed, 75.0f);
        ImGui::TableSetupColumn("Scores", ImGuiTableColumnFlags_WidthFixed, 82.0f);
        ImGui::TableSetupColumn("Reason", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableHeadersRow();

        for (auto it = history.rbegin(); it != history.rend(); ++it) {
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            ImGui::TextUnformatted(it->timestamp.c_str());
            ImGui::TableSetColumnIndex(1);
            ImGui::Text("%s", formatBytes(it->file_offset).c_str());
            ImGui::TableSetColumnIndex(2);
            if (it->switched) {
                ImGui::TextColored(kColAmber, "%s->%s",
                                   toString(it->previous_protocol), toString(it->selected_protocol));
            } else {
                ImGui::Text("%s", toString(it->selected_protocol));
            }
            ImGui::TableSetColumnIndex(3);
            ImGui::Text("%.0f / %.0f", it->tcp_score, it->udp_score);
            ImGui::TableSetColumnIndex(4);
            ImGui::TextUnformatted(it->reason.c_str());
        }
        ImGui::EndTable();
    }
}

void DashboardApp::renderNetworkMonitorPanel() {
    ImGui::TextColored(kColCyan, "REAL-TIME NETWORK MONITORING (Measured vs Estimated)");
    ImGui::Separator();

    NetworkSnapshot snap = client_->latestNetworkSnapshot();
    auto hist = client_->networkMonitor().history(120);

    // Numeric summary grid
    if (ImGui::BeginTable("MetricsSummary", 5, ImGuiTableFlags_BordersInnerV)) {
        ImGui::TableNextRow();
        ImGui::TableSetColumnIndex(0);
        ImGui::TextColored(kColMuted, "RTT (Measured / Est)");
        ImGui::Text("%.2f / %.2f ms", snap.measured_rtt_ms, snap.estimated_srtt_ms);

        ImGui::TableSetColumnIndex(1);
        ImGui::TextColored(kColMuted, "Packet Loss (Meas / Est)");
        ImGui::TextColored(snap.measured_probe_loss_pct >= 1.5 ? kColRose : kColEmerald,
                           "%.2f%% / %.2f%%", snap.measured_probe_loss_pct, snap.estimated_loss_pct);

        ImGui::TableSetColumnIndex(2);
        ImGui::TextColored(kColMuted, "Jitter (Meas / RFC3550)");
        ImGui::Text("%.2f / %.2f ms", snap.measured_jitter_ms, snap.estimated_jitter_ms);

        ImGui::TableSetColumnIndex(3);
        ImGui::TextColored(kColMuted, snap.has_measured_throughput ? "Throughput (Measured)" : "Bandwidth (Est)");
        ImGui::TextColored(kColCyan, "%.2f Mbps",
                           snap.has_measured_throughput ? snap.measured_throughput_mbps : snap.estimated_bandwidth_mbps);

        ImGui::TableSetColumnIndex(4);
        ImGui::TextColored(kColMuted, "Retransmissions (Meas)");
        ImGui::Text("%llu (%.2f%%)",
                    static_cast<unsigned long long>(snap.measured_retransmissions),
                    snap.estimated_retrans_rate_pct);
        ImGui::EndTable();
    }

    std::vector<float> tp_meas, tp_est, rtt_meas, rtt_est;
    tp_meas.reserve(hist.size());
    tp_est.reserve(hist.size());
    rtt_meas.reserve(hist.size());
    rtt_est.reserve(hist.size());
    for (const auto& h : hist) {
        tp_meas.push_back(static_cast<float>(h.measured_throughput_mbps));
        tp_est.push_back(static_cast<float>(h.estimated_bandwidth_mbps));
        rtt_meas.push_back(static_cast<float>(h.measured_rtt_ms));
        rtt_est.push_back(static_cast<float>(h.estimated_srtt_ms));
    }

    float chart_h = std::max(85.0f, (ImGui::GetContentRegionAvail().y - 52.0f) * 0.5f);
    drawDualLineChart("Throughput", "Mbps",
                      tp_meas, "Measured", IM_COL32(56, 189, 248, 255),
                      tp_est, "Estimated EWMA", IM_COL32(245, 158, 11, 220), chart_h);
    drawDualLineChart("Round-Trip Latency", "ms",
                      rtt_meas, "Measured RTT", IM_COL32(16, 185, 129, 255),
                      rtt_est, "Estimated SRTT", IM_COL32(245, 158, 11, 220), chart_h);
}

void DashboardApp::renderAnalyticsPanel() {
    ImGui::TextColored(kColCyan, "PERFORMANCE COMPARISON & ANALYTICS");
    ImGui::Separator();

    const bool busy = worker_busy_.load();
    const bool connected = client_->isTcpConnected();

    ImGui::BeginDisabled(busy || !connected);
    if (ImGui::Button("Run Benchmark Suite (TCP vs UDP vs Adaptive)")) {
        startAsyncBenchmark();
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::PushItemWidth(-120);
    ImGui::InputText("##csvpath", csv_export_path_, sizeof(csv_export_path_));
    ImGui::PopItemWidth();
    ImGui::SameLine();
    if (ImGui::Button("Export CSV")) {
        Status st = client_->metricsCollector().exportCsv(csv_export_path_);
        std::lock_guard<std::mutex> lk(state_mutex_);
        status_banner_ = st ? ("Exported CSV report to " + std::string(csv_export_path_))
                            : ("CSV export failed: " + st.message);
        status_is_error_ = !st.ok;
    }

    auto summary = client_->metricsCollector().summarizeByMode();
    auto recs = client_->metricsCollector().records();

    float tp_vals[3] = {
        static_cast<float>(summary[0].avg_throughput_mbps),
        static_cast<float>(summary[1].avg_throughput_mbps),
        static_cast<float>(summary[2].avg_throughput_mbps)
    };
    float dur_vals[3] = {
        static_cast<float>(summary[0].avg_duration_ms),
        static_cast<float>(summary[1].avg_duration_ms),
        static_cast<float>(summary[2].avg_duration_ms)
    };

    float half_w = (ImGui::GetContentRegionAvail().x - 8.0f) * 0.5f;
    ImGui::BeginChild("ChartTP", ImVec2(half_w, 125), false);
    drawModeBarChart("##tpbars", "Avg Throughput", "Mbps", tp_vals, 100.0f);
    ImGui::EndChild();
    ImGui::SameLine();
    ImGui::BeginChild("ChartDur", ImVec2(0, 125), false);
    drawModeBarChart("##durbars", "Avg Duration", "ms", dur_vals, 100.0f);
    ImGui::EndChild();

    if (ImGui::BeginTable("BenchmarkHistoryTable", 7,
                          ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY,
                          ImVec2(0, 0))) {
        ImGui::TableSetupColumn("Mode");
        ImGui::TableSetupColumn("Proto");
        ImGui::TableSetupColumn("Size");
        ImGui::TableSetupColumn("Dur (ms)");
        ImGui::TableSetupColumn("Mbps");
        ImGui::TableSetupColumn("Retx");
        ImGui::TableSetupColumn("SHA-256");
        ImGui::TableHeadersRow();

        for (auto it = recs.rbegin(); it != recs.rend(); ++it) {
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            ImGui::TextUnformatted(toString(it->mode));
            ImGui::TableSetColumnIndex(1);
            ImGui::Text("%s->%s", toString(it->initial_protocol), toString(it->final_protocol));
            ImGui::TableSetColumnIndex(2);
            ImGui::Text("%s", formatBytes(it->file_size_bytes).c_str());
            ImGui::TableSetColumnIndex(3);
            ImGui::Text("%.1f", it->duration_ms);
            ImGui::TableSetColumnIndex(4);
            ImGui::Text("%.2f", it->avg_throughput_mbps);
            ImGui::TableSetColumnIndex(5);
            ImGui::Text("%llu", static_cast<unsigned long long>(it->retransmissions));
            ImGui::TableSetColumnIndex(6);
            ImGui::TextColored(it->sha256_verified ? kColEmerald : kColRose,
                               "%s", it->sha256_verified ? "OK" : "FAIL");
        }
        ImGui::EndTable();
    }
}

void DashboardApp::renderLogsPanel() {
    ImGui::TextColored(kColCyan, "ENGINE EVENT LOGS");
    ImGui::SameLine();
    if (ImGui::SmallButton("Clear")) {
        Logger::instance().clearEntries();
    }
    ImGui::Separator();

    auto entries = Logger::instance().recentEntries(200);
    ImGui::BeginChild("LogScroll", ImVec2(0, 0), false);
    for (const auto& e : entries) {
        ImVec4 col = kColMuted;
        if (e.level == LogLevel::WARN) col = kColAmber;
        else if (e.level == LogLevel::ERROR) col = kColRose;
        else if (e.component == "Adaptive") col = kColEmerald;
        ImGui::TextColored(col, "[%s] [%s] %s", e.timestamp.c_str(), e.component.c_str(), e.message.c_str());
    }
    if (ImGui::GetScrollY() >= ImGui::GetScrollMaxY()) {
        ImGui::SetScrollHereY(1.0f);
    }
    ImGui::EndChild();
}

void DashboardApp::scanBrowserDirectory(const std::string& dir) {
    browser_entries_.clear();
    browser_is_dir_.clear();
    std::error_code ec;
    std::filesystem::path p(dir);
    if (!std::filesystem::exists(p, ec)) return;
    browser_current_dir_ = std::filesystem::canonical(p, ec).string();
    if (browser_current_dir_.empty()) browser_current_dir_ = dir;

    std::vector<std::pair<bool, std::string>> items;
    for (const auto& entry : std::filesystem::directory_iterator(browser_current_dir_, ec)) {
        items.emplace_back(entry.is_directory(ec), entry.path().filename().string());
    }
    std::sort(items.begin(), items.end(), [](const auto& a, const auto& b) {
        if (a.first != b.first) return a.first > b.first;
        return a.second < b.second;
    });
    for (const auto& it : items) {
        browser_is_dir_.push_back(it.first);
        browser_entries_.push_back(it.second);
    }
}

void DashboardApp::renderFileBrowserModal() {
    if (open_file_browser_) {
        ImGui::OpenPopup("Select Local File");
        open_file_browser_ = false;
    }
    ImGui::SetNextWindowSize(ImVec2(620, 440), ImGuiCond_FirstUseEver);
    if (ImGui::BeginPopupModal("Select Local File", nullptr, ImGuiWindowFlags_None)) {
        ImGui::TextWrapped("Directory: %s", browser_current_dir_.c_str());
        if (ImGui::Button("Up (..)")) {
            auto parent = std::filesystem::path(browser_current_dir_).parent_path();
            if (!parent.empty()) scanBrowserDirectory(parent.string());
        }
        ImGui::SameLine();
        if (ImGui::Button("Workspace Root")) {
            scanBrowserDirectory(std::filesystem::current_path().string());
        }
        ImGui::Separator();

        ImGui::BeginChild("BrowserList", ImVec2(0, -36), true);
        for (size_t i = 0; i < browser_entries_.size(); ++i) {
            std::string label = (browser_is_dir_[i] ? "[DIR] " : "      ") + browser_entries_[i];
            if (ImGui::Selectable(label.c_str(), false, ImGuiSelectableFlags_AllowDoubleClick)) {
                std::filesystem::path full = std::filesystem::path(browser_current_dir_) / browser_entries_[i];
                if (browser_is_dir_[i]) {
                    scanBrowserDirectory(full.string());
                    break;
                } else {
                    std::snprintf(upload_path_, sizeof(upload_path_), "%s", full.string().c_str());
                    ImGui::CloseCurrentPopup();
                    break;
                }
            }
        }
        ImGui::EndChild();

        if (ImGui::Button("Cancel", ImVec2(100, 0))) {
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
}

void DashboardApp::refreshRemoteFiles() {
    if (!client_ || !client_->isTcpConnected() || worker_busy_.load()) return;
    auto res = client_->listRemoteFiles();
    std::lock_guard<std::mutex> lk(state_mutex_);
    if (res) {
        remote_files_ = std::move(res.value);
        if (selected_remote_idx_ >= static_cast<int>(remote_files_.size())) {
            selected_remote_idx_ = -1;
        }
    } else {
        status_banner_ = "List remote files failed: " + res.status.message;
        status_is_error_ = true;
    }
}

void DashboardApp::startAsyncUpload() {
    joinWorker();
    cancel_requested_.store(false);
    worker_busy_.store(true);

    const std::string local_path = upload_path_;
    const std::string rname = remote_name_override_;
    const TransferMode mode = static_cast<TransferMode>(selected_mode_idx_);

    worker_thread_ = std::thread([this, local_path, rname, mode]() {
        auto cb = [this](const TransferProgress& p) {
            std::lock_guard<std::mutex> lk(state_mutex_);
            live_progress_ = p;
            has_transfer_ = true;
        };

        auto res = client_->uploadFile(local_path, mode, rname, cb, &cancel_requested_);
        {
            std::lock_guard<std::mutex> lk(state_mutex_);
            if (res) {
                status_banner_ = "Upload complete (" + std::string(toString(res.value.final_protocol)) +
                                 ", " + std::to_string(static_cast<int>(res.value.avg_throughput_mbps)) +
                                 " Mbps, SHA256=" + (res.value.sha256_verified ? "OK)" : "FAIL)");
                status_is_error_ = false;
            } else {
                live_progress_.state = TransferState::FAILED;
                live_progress_.error_message = res.status.message;
                has_transfer_ = true;
                status_banner_ = "Upload failed: " + res.status.message;
                status_is_error_ = true;
            }
        }
        if (res && client_->isTcpConnected()) {
            auto lres = client_->listRemoteFiles();
            if (lres) {
                std::lock_guard<std::mutex> lk(state_mutex_);
                remote_files_ = std::move(lres.value);
                if (selected_remote_idx_ >= static_cast<int>(remote_files_.size())) {
                    selected_remote_idx_ = -1;
                }
            }
        }
        worker_busy_.store(false);
    });
}

void DashboardApp::startAsyncDownload() {
    std::string rname;
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        if (selected_remote_idx_ < 0 || selected_remote_idx_ >= static_cast<int>(remote_files_.size())) {
            return;
        }
        rname = remote_files_[selected_remote_idx_].filename;
    }

    joinWorker();
    cancel_requested_.store(false);
    worker_busy_.store(true);

    const std::string dest = (std::filesystem::path(download_dest_dir_) / rname).string();
    const TransferMode mode = static_cast<TransferMode>(selected_mode_idx_);

    worker_thread_ = std::thread([this, rname, dest, mode]() {
        auto cb = [this](const TransferProgress& p) {
            std::lock_guard<std::mutex> lk(state_mutex_);
            live_progress_ = p;
            has_transfer_ = true;
        };

        auto res = client_->downloadFile(rname, dest, mode, cb, &cancel_requested_);
        {
            std::lock_guard<std::mutex> lk(state_mutex_);
            if (res) {
                status_banner_ = "Downloaded '" + rname + "' (" +
                                 std::to_string(static_cast<int>(res.value.avg_throughput_mbps)) +
                                 " Mbps, SHA256=" + (res.value.sha256_verified ? "OK)" : "FAIL)");
                status_is_error_ = false;
            } else {
                live_progress_.state = TransferState::FAILED;
                live_progress_.error_message = res.status.message;
                has_transfer_ = true;
                status_banner_ = "Download failed: " + res.status.message;
                status_is_error_ = true;
            }
        }
        worker_busy_.store(false);
    });
}

void DashboardApp::startAsyncBenchmark() {
    joinWorker();
    cancel_requested_.store(false);
    worker_busy_.store(true);

    std::string target_file = upload_path_;
    worker_thread_ = std::thread([this, target_file]() mutable {
        bool created_temp = false;
        if (target_file.empty() || !std::filesystem::exists(target_file)) {
            target_file = "transfers/benchmark_payload_2mb.bin";
            writeBenchmarkTempPayload(target_file, 2 * 1024 * 1024);
            created_temp = true;
        }

        auto cb = [this](const TransferProgress& p) {
            std::lock_guard<std::mutex> lk(state_mutex_);
            live_progress_ = p;
            has_transfer_ = true;
        };

        std::string label = toString(client_->latestNetworkSnapshot().quality);
        auto res = client_->runBenchmarkSuite(target_file, label, cb, &cancel_requested_);
        {
            std::lock_guard<std::mutex> lk(state_mutex_);
            if (res) {
                status_banner_ = "Benchmark complete (TCP / UDP / Adaptive). Export CSV anytime.";
                status_is_error_ = false;
            } else {
                status_banner_ = "Benchmark failed: " + res.status.message;
                status_is_error_ = true;
            }
        }
        if (created_temp) {
            std::error_code ec;
            std::filesystem::remove(target_file, ec);
        }
        if (res && client_->isTcpConnected()) {
            auto lres = client_->listRemoteFiles();
            if (lres) {
                std::lock_guard<std::mutex> lk(state_mutex_);
                remote_files_ = std::move(lres.value);
                if (selected_remote_idx_ >= static_cast<int>(remote_files_.size())) {
                    selected_remote_idx_ = -1;
                }
            }
        }
        worker_busy_.store(false);
    });
}

} // namespace aifts
