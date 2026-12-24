#include "app/app.h"

#include <atomic>
#include <chrono>

#include "core/input.h"

// What the runtime asks of this title on the Switch: src/common/game_info.cpp without the PC's setup window and
// caption font.
namespace {

// Port 1 always reads as connected (see TcPad in src/common/game_info.cpp): Joy-Con being attached or detached drops
// the pad for a moment, which would put the game into its slow "reconnect the controller" loop.
void TcPad(int port, input::Pad& p) {
    static std::atomic<int64_t> last_seen[4] = {};
    if (port < 0 || port > 3) return;
    int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(
                      std::chrono::steady_clock::now().time_since_epoch()).count();
    if (p.connected) {
        last_seen[port] = now;
        return;
    }
    int64_t seen = last_seen[port];
    if (port == 0 || (seen && now - seen < 3000)) {
        p = input::Pad{};
        p.connected = true;
    }
}

}  // namespace

void TcUi(double fps);  // src/game/hooks.cpp

const app::GameInfo app::kGame = {
    .title = L"True Crime: Streets of LA",
    .short_title = L"True Crime",
    .name = L"TrueCrimeLA",
    .log = "truecrime",
    .settings = "settings.toml",
    .splash = L"splash",
    .missing = L"Put the game's files in the rekanged/game folder: default.xbe with its Data folder beside it.",
    .images = {{"default.xbe", "TrueCrimeLA"}},
    .options = {},
    .load = nullptr,
    .save = nullptr,
    .init = nullptr,
    .loaded = nullptr,
    .window = nullptr,
    .message = nullptr,
    .ui = TcUi,
    .pad = TcPad,
    .rumble = nullptr,
};
