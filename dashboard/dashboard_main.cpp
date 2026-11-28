#include "dashboard/dashboard_app.hpp"

#include <string>

int main(int argc, char* argv[]) {
    int max_frames = 0;
    for (int i = 1; i < argc; ++i) {
        if (std::string(argv[i]) == "--smoke-frames" && i + 1 < argc) {
            max_frames = std::stoi(argv[++i]);
        }
    }
    aifts::DashboardApp app;
    return app.run(max_frames);
}
