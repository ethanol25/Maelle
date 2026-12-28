/*
    Copyright 2026 michyprima

    This file is part of Maelle.

    Maelle is free software: you can redistribute it and/or modify it
    under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 3 of the License, or
    (at your option) any later version.

    Maelle is distributed in the hope that it will be useful, but
    WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU
    General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with Maelle. If not, see <https://www.gnu.org/licenses/>.
*/

#pragma once

#include <cstdint>
#include <string>
#include <vector>

class Core;

struct AchievementInfo {
    std::string title, description;
    std::string progress; // Like 3/10, or empty if it isn't measured
    uint32_t points = 0;
    bool unlocked = false;
    bool supported = true;
};

// RetroAchievements through rcheevos' rc_client
// The emulator thread checks achievements after each frame, and a thread on core 2 does everything that can take a while:
// hashing the ROM, talking to the server and reading its answers. Game memory is only read by the emulator thread, or by
// the UI thread while the emulator is stopped. Everything else here is for the UI thread, and only while it's stopped
// Only casual mode is used, since hardcore needs the server to know the emulator, and the emulator to block save states
// and cheats
class RetroAchievements {
public:
    // Settings; the password is never kept, only the token the server gives for it
    static int enabled;
    static std::string user, token;

    enum LoginState { LOGIN_NONE, LOGIN_BUSY, LOGIN_DONE, LOGIN_FAILED };

    static void setVersion(const std::string &version);

    // Log in with a password, which goes on in the background; once it's done, the user and token are set
    static void login(const std::string &name, const std::string &password);
    static LoginState loginState(std::string &error);
    static void logout();

    // Start a game's achievements, or reset them if it's the game that's already running
    static void startGame(const std::string &path, bool gba);
    static void closeGame();

    // Called after each emulated frame, and regularly while the emulator is stopped
    static void frame(Core *core);
    static void idle(Core *core);

    // Progress towards achievements, like hit counts, which belongs in save states
    static std::vector<uint8_t> saveProgress();
    static void loadProgress(const std::vector<uint8_t> &progress);

    // What to show over the game, which can be taken while it runs
    static bool takeNotice(std::string &text);
    static std::vector<std::string> indicators();

    // The game's achievements, locked ones first; returns false with the reason as the title if there are none to show
    static bool list(std::string &title, std::vector<AchievementInfo> &achievements);

    // End the network thread. Unlocks still being sent get a few seconds, unless the system is already closing the app
    static void stop(bool closing = false);
};
