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

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>

#include <coreinit/debug.h>
#include <coreinit/thread.h>
#include <coreinit/time.h>
#include <curl/curl.h>
#include <nn/ac.h>

#include "retro_achievements.h"
#include "../../core/core.h"
#include "../../core/file_lock.h"
#include "../../core/worker_thread.h"

#define RC_HASH_NO_DISC
#define RC_HASH_NO_ENCRYPTED
#define RC_HASH_NO_ZIP
#include "../../core/rcheevos/include/rc_client.h"
#include "../../core/rcheevos/include/rc_consoles.h"
#include "../../core/rcheevos/include/rc_error.h"
#include "../../core/rcheevos/include/rc_hash.h"

// Mozilla's root certificates
extern const uint8_t cacert_pem[], cacert_pem_end[];

int RetroAchievements::enabled = 1;
std::string RetroAchievements::user, RetroAchievements::token;

namespace {

typedef std::chrono::steady_clock Clock;

struct Request {
    std::string url, post, type;
    bool unlock = false; // Whether it sends an unlock or a score, which would be lost if it isn't sent before exiting
    rc_client_server_callback_t callback = nullptr;
    void *data = nullptr;
};

rc_client_t *client = nullptr;
WorkerThread *worker = nullptr;
std::string userAgent = "Maelle/0.0 (Wii U)";

// The network thread's work, protected by its mutex
std::mutex workMutex;
std::condition_variable workCond;
std::deque<Request> requests;
bool sendingUnlock = false; // Whether the request being sent is an unlock
bool quit = false, abandon = false;
Clock::time_point deadline;
std::string hashPath; // ROM to hash
bool hashGba = false;

// The game being played
std::mutex gameMutex;
std::atomic<uint32_t> generation(0);
std::atomic<bool> gameActive(false);
std::string gamePath;
bool gameGba = false;
bool hashing = false;

Core *readCore = nullptr; // Whose memory is read; only set by the thread that's about to read it
FILE *hashFile = nullptr;
uint32_t hashGeneration = 0;

// What the UI shows, protected by its mutex
std::mutex showMutex;
std::deque<std::string> notices;
std::map<uint32_t, std::string> trackers, challenges;
std::string progress;
RetroAchievements::LoginState loginResult = RetroAchievements::LOGIN_NONE;
uint32_t loginAttempt = 0; // Tells an old login's result from the current one's
std::string loginError, loginUser, loginToken;

// The server sends its warnings, like not knowing the emulator, as achievements that unlock right away, with IDs from
// this one (RC_CLIENT_ACHIEVEMENT_WARNING_ID in rcheevos' rc_client_game.h)
const uint32_t firstWarningId = 101000001;

void addNotice(const std::string &text) {
    std::lock_guard<std::mutex> guard(showMutex);
    if (notices.size() < 16) notices.push_back(text);
}

uint32_t readMemory(uint32_t address, uint8_t *buffer, uint32_t size, rc_client_t *) {
    // Read game memory at an address of rcheevos' memory maps (rc_consoleinfo.c)
    // Guest memory is kept in the guest's byte order, so it's copied as it is
    const uint8_t *source = nullptr;
    uint32_t length = 0, space = 0;
    if (!readCore) return 0;
    if (gameGba) {
        if (address < 0x8000) { // On-chip WRAM
            source = readCore->memory.gbaChipWram();
            length = space = 0x8000;
        }
        else if (address < 0x48000) { // On-board WRAM
            address -= 0x8000;
            source = readCore->memory.mainRam();
            length = space = 0x40000;
        }
        else if (address < 0x58000) { // Cartridge save
            address -= 0x48000;
            source = readCore->cartridgeGba.getSave();
            length = source ? std::min(std::max(readCore->cartridgeGba.getSaveSize(), 0), 0x10000) : 0;
            space = 0x10000;
        }
    }
    else if (address < 0x1000000) { // Main RAM, at the same addresses for the DS's 4MB and the DSi's 16MB
        source = readCore->memory.mainRam();
        length = space = std::min<uint32_t>(readCore->memory.mainRamSize(), 0x1000000);
    }
    else if (address < 0x1004000) { // Data TCM
        address -= 0x1000000;
        source = readCore->memory.dataTcmData();
        length = space = 0x4000;
    }

    // Achievements that read an address where nothing is get disabled for good, so the part of the save area a game's
    // save doesn't fill, which can be all of it until the save type is detected, reads as zeros instead
    if (address >= space) return 0;
    size = std::min(size, space - address);
    uint32_t count = (address < length) ? std::min(size, length - address) : 0;
    if (count) memcpy(buffer, &source[address], count);
    if (count < size) memset(&buffer[count], 0, size - count);
    return size;
}

void serverCall(const rc_api_request_t *request, rc_client_server_callback_t callback, void *data, rc_client_t *) {
    // Queue a request for the network thread, copying it since it's freed after this
    Request copy;
    copy.url = request->url;
    if (request->post_data) copy.post = request->post_data;
    if (request->content_type) copy.type = request->content_type;
    copy.unlock = copy.post.find("r=awardachievement") != std::string::npos ||
        copy.post.find("r=submitlbentry") != std::string::npos;
    copy.callback = callback;
    copy.data = data;
    std::lock_guard<std::mutex> guard(workMutex);
    requests.push_back(std::move(copy));
    workCond.notify_one();
}

void handleEvent(const rc_client_event_t *event, rc_client_t *client) {
    // Keep copies of what events say for the UI thread, since they come from the emulator and network threads
    switch (event->type) {
    case RC_CLIENT_EVENT_ACHIEVEMENT_TRIGGERED:
        if (event->achievement->id >= firstWarningId) {
            // Some of their titles already start with this
            std::string title = event->achievement->title;
            addNotice(title.rfind("Warning: ", 0) == 0 ? title : "Warning: " + title);
            break;
        }
        addNotice(std::string("Achievement unlocked: ") + event->achievement->title + " (" +
            std::to_string(event->achievement->points) + ")");
        break;

    case RC_CLIENT_EVENT_LEADERBOARD_STARTED:
        addNotice(std::string("Leaderboard attempt started: ") + event->leaderboard->title);
        break;

    case RC_CLIENT_EVENT_LEADERBOARD_FAILED:
        addNotice(std::string("Leaderboard attempt failed: ") + event->leaderboard->title);
        break;

    case RC_CLIENT_EVENT_LEADERBOARD_SUBMITTED:
        addNotice(std::string("Submitted ") + event->leaderboard->tracker_value + " to " + event->leaderboard->title);
        break;

    case RC_CLIENT_EVENT_LEADERBOARD_SCOREBOARD:
        addNotice("Rank " + std::to_string(event->leaderboard_scoreboard->new_rank) + " of " +
            std::to_string(event->leaderboard_scoreboard->num_entries) + ": " + event->leaderboard->title);
        break;

    case RC_CLIENT_EVENT_LEADERBOARD_TRACKER_SHOW:
    case RC_CLIENT_EVENT_LEADERBOARD_TRACKER_UPDATE: {
        std::lock_guard<std::mutex> guard(showMutex);
        trackers[event->leaderboard_tracker->id] = event->leaderboard_tracker->display;
        break;
    }

    case RC_CLIENT_EVENT_LEADERBOARD_TRACKER_HIDE: {
        std::lock_guard<std::mutex> guard(showMutex);
        trackers.erase(event->leaderboard_tracker->id);
        break;
    }

    case RC_CLIENT_EVENT_ACHIEVEMENT_CHALLENGE_INDICATOR_SHOW: {
        std::lock_guard<std::mutex> guard(showMutex);
        challenges[event->achievement->id] = event->achievement->title;
        break;
    }

    case RC_CLIENT_EVENT_ACHIEVEMENT_CHALLENGE_INDICATOR_HIDE: {
        std::lock_guard<std::mutex> guard(showMutex);
        challenges.erase(event->achievement->id);
        break;
    }

    case RC_CLIENT_EVENT_ACHIEVEMENT_PROGRESS_INDICATOR_SHOW:
    case RC_CLIENT_EVENT_ACHIEVEMENT_PROGRESS_INDICATOR_UPDATE: {
        std::lock_guard<std::mutex> guard(showMutex);
        progress = std::string(event->achievement->title) + ": " + event->achievement->measured_progress;
        break;
    }

    case RC_CLIENT_EVENT_ACHIEVEMENT_PROGRESS_INDICATOR_HIDE: {
        std::lock_guard<std::mutex> guard(showMutex);
        progress.clear();
        break;
    }

    case RC_CLIENT_EVENT_GAME_COMPLETED: {
        const rc_client_game_t *game = rc_client_get_game_info(client);
        addNotice(std::string("All achievements unlocked: ") + (game ? game->title : ""));
        break;
    }

    case RC_CLIENT_EVENT_SUBSET_COMPLETED:
        addNotice(std::string("All achievements unlocked: ") + event->subset->title);
        break;

    case RC_CLIENT_EVENT_SERVER_ERROR:
        addNotice(std::string("RetroAchievements error: ") +
            (event->server_error->error_message ? event->server_error->error_message : "Unknown"));
        break;

    case RC_CLIENT_EVENT_DISCONNECTED:
        addNotice("RetroAchievements can't be reached, unlocks will be sent later");
        break;

    case RC_CLIENT_EVENT_RECONNECTED:
        addNotice("RetroAchievements is back, all unlocks were sent");
        break;
    }
}

size_t receiveBody(char *data, size_t size, size_t count, void *body) {
    // Add to a response, giving up if it's far bigger than any should be or doesn't fit in memory
    std::string *string = (std::string*)body;
    if (string->size() + size * count > 0x1000000) return 0;
    try {
        string->append(data, size * count);
    }
    catch (std::bad_alloc &) {
        return 0;
    }
    return size * count;
}

int checkQuit(void *, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
    // Stop a transfer when closing, which curl asks about at least once a second
    std::lock_guard<std::mutex> guard(workMutex);
    return quit && (abandon || !sendingUnlock || Clock::now() > deadline);
}

int sendRequest(CURL *curl, const Request &request, std::string &body) {
    // Send a request and get its response, returning the HTTP status, or an error with its description as the body
    // Resetting the handle keeps its connection, so requests after the first don't need another handshake
    char error[CURL_ERROR_SIZE] = {};
    curl_blob certificates;
    certificates.data = (void*)cacert_pem;
    certificates.len = cacert_pem_end - cacert_pem;
    certificates.flags = CURL_BLOB_NOCOPY;
    curl_easy_reset(curl);
    curl_easy_setopt(curl, CURLOPT_URL, request.url.c_str());
    curl_easy_setopt(curl, CURLOPT_USERAGENT, userAgent.c_str());

    // The Wii U's curl looks for certificates in a system folder that apps can't read, and fails if that's left set
    curl_easy_setopt(curl, CURLOPT_CAINFO_BLOB, &certificates);
    curl_easy_setopt(curl, CURLOPT_CAPATH, nullptr);
    curl_easy_setopt(curl, CURLOPT_CAINFO, nullptr);

    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 15L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 60L);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, checkQuit);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, receiveBody);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &body);
    curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, error);
    curl_slist *headers = nullptr;
    if (!request.post.empty()) {
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, request.post.c_str());
        curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, (long)request.post.size());
        if (!request.type.empty()) headers = curl_slist_append(headers, ("Content-Type: " + request.type).c_str());
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    }

    CURLcode result = curl_easy_perform(curl);
    long status = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
    curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, nullptr);
    curl_slist_free_all(headers);
    if (result == CURLE_OK) return status;
    body = error[0] ? error : curl_easy_strerror(result);
    return RC_API_SERVER_RESPONSE_RETRYABLE_CLIENT_ERROR;
}

bool connectNetwork(bool &opened) {
    // Connect the console to its network if it isn't already, like after emulated Wi-Fi closed the connection
    BOOL connected = FALSE;
    if (NNResult_IsSuccess(ACIsApplicationConnected(&connected)) && connected) return true;
    if (opened) ACClose();
    return opened = NNResult_IsSuccess(ACConnect());
}

void *openFile(const char *path) {
    std::lock_guard<FileLock> guard(fileLock());
    return hashFile = fopen(path, "rb");
}

void seekFile(void *file, int64_t offset, int origin) {
    std::lock_guard<FileLock> guard(fileLock());
    fseek((FILE*)file, offset, origin);
}

int64_t tellFile(void *file) {
    std::lock_guard<FileLock> guard(fileLock());
    return ftell((FILE*)file);
}

size_t readFile(void *file, void *buffer, size_t size) {
    // Read in small parts, letting other threads use files in between, since the game may be streaming its ROM
    size_t total = 0;
    while (total < size && generation.load() == hashGeneration) {
        size_t part = std::min<size_t>(size - total, 0x10000), count;
        {
            std::lock_guard<FileLock> guard(fileLock());
            count = fread((uint8_t*)buffer + total, 1, part, (FILE*)file);
        }
        total += count;
        if (count < part) break;
        if (fileLock().contended()) OSSleepTicks(OSMillisecondsToTicks(1));
    }
    return total;
}

void closeFile(void *file) {
    std::lock_guard<FileLock> guard(fileLock());
    fclose((FILE*)file);
    hashFile = nullptr;
}

void gameLoaded(int result, const char *error, rc_client_t *client, void *) {
    // Say how many achievements a game has once it's loaded, or why it wasn't
    // Without a login there's nothing to add, since a failed one already said why
    if (result == RC_OK) {
        rc_client_user_game_summary_t summary;
        rc_client_get_user_game_summary(client, &summary);
        const rc_client_game_t *game = rc_client_get_game_info(client);
        std::string title = game ? game->title : "RetroAchievements";
        if (summary.num_promoted_achievements)
            addNotice(title + ": " + std::to_string(summary.num_unlocked_achievements) + " of " +
                std::to_string(summary.num_promoted_achievements) + " achievements unlocked");
        else
            addNotice(title + " has no achievements for this ROM");
        if (summary.num_unsupported_achievements)
            addNotice(std::to_string(summary.num_unsupported_achievements) + " achievements aren't supported");
    }
    else if (result == RC_NO_GAME_LOADED) {
        addNotice("RetroAchievements doesn't know this ROM");
    }
    else if (result != RC_ABORTED && result != RC_LOGIN_REQUIRED) {
        addNotice(std::string("Achievements couldn't be loaded: ") + (error ? error : rc_error_str(result)));
    }
}

void hashGame(const std::string &path, bool gba) {
    // Identify a ROM by its hash and start loading its achievements
    rc_hash_iterator_t iterator;
    rc_hash_initialize_iterator(&iterator, path.c_str(), nullptr, 0);
    iterator.callbacks.filereader.open = openFile;
    iterator.callbacks.filereader.seek = seekFile;
    iterator.callbacks.filereader.tell = tellFile;
    iterator.callbacks.filereader.read = readFile;
    iterator.callbacks.filereader.close = closeFile;
    char hash[33] = {};
    bool success = rc_hash_generate(hash, gba ? RC_CONSOLE_GAMEBOY_ADVANCE : RC_CONSOLE_NINTENDO_DS, &iterator);
    rc_hash_destroy_iterator(&iterator);

    // Some failures, like a ROM too short to have a header, leave the file open
    if (hashFile) closeFile(hashFile);

    // Reading stops early when the game is closed, so the hash is only right if it's still the same one
    std::lock_guard<std::mutex> guard(gameMutex);
    if (generation.load() != hashGeneration) return;
    hashing = false;
    if (success)
        rc_client_begin_load_game(client, hash, gameLoaded, nullptr);
    else
        addNotice("Achievements couldn't be loaded: The ROM couldn't be read");
}

void runWorker() {
    // Connect to the network and handle requests and ROMs to hash until told to quit
    OSSetThreadName(OSGetCurrentThread(), "Maelle Achievements");
    ACInitialize();
    bool opened = false;
    CURL *curl = nullptr;
    bool curlReady = curl_global_init(CURL_GLOBAL_DEFAULT) == CURLE_OK;
    if (curlReady) curl = curl_easy_init();

    std::unique_lock<std::mutex> lock(workMutex);
    while (true) {
        workCond.wait(lock, [] { return quit || !requests.empty() || !hashPath.empty(); });
        if (abandon) break;
        if (!requests.empty()) {
            // Send a request, or fail it if there's no time left for it, since its callback has to be called either way
            Request request = std::move(requests.front());
            requests.pop_front();
            bool drop = quit && (!request.unlock || Clock::now() > deadline);
            sendingUnlock = request.unlock;
            lock.unlock();
            std::string body = "Closing";
            int status = RC_API_SERVER_RESPONSE_CLIENT_ERROR;
            if (!drop) {
                body = "No network connection";
                status = RC_API_SERVER_RESPONSE_RETRYABLE_CLIENT_ERROR;
                if (curl && connectNetwork(opened)) {
                    body.clear();
                    status = sendRequest(curl, request, body);
                }
            }

            // Nothing can be sent again once closing, so don't let it wait for that
            lock.lock();
            sendingUnlock = false;
            if (abandon) break;
            if (quit && status == RC_API_SERVER_RESPONSE_RETRYABLE_CLIENT_ERROR)
                status = RC_API_SERVER_RESPONSE_CLIENT_ERROR;
            lock.unlock();
            rc_api_server_response_t response = {};
            response.body = body.c_str();
            response.body_length = body.size();
            response.http_status_code = status;
            request.callback(&response, request.data);

            // The login request has the password in it
            std::fill(request.post.begin(), request.post.end(), 0);
            lock.lock();
        }
        else if (quit) {
            break;
        }
        else {
            std::string path;
            path.swap(hashPath);
            bool gba = hashGba;
            hashGeneration = generation.load();
            lock.unlock();
            hashGame(path, gba);
            lock.lock();
        }
    }
    lock.unlock();

    // Close the sockets and the connection, which the system waits on otherwise
    if (curl) curl_easy_cleanup(curl);
    if (curlReady) curl_global_cleanup();
    if (opened) ACClose();
    ACFinalize();
}

void loggedIn(int result, const char *error, rc_client_t *client, void *attempt) {
    // Keep the result of a login for the UI thread, with the token that's used instead of the password from then on
    const rc_client_user_t *info = (result == RC_OK) ? rc_client_get_user_info(client) : nullptr;
    std::lock_guard<std::mutex> guard(showMutex);
    if ((uint32_t)(uintptr_t)attempt != loginAttempt) return;
    if (info) {
        loginUser = info->username;
        loginToken = info->token;
        loginResult = RetroAchievements::LOGIN_DONE;
        return;
    }
    loginError = error ? error : rc_error_str(result);
    loginResult = RetroAchievements::LOGIN_FAILED;
}

void tokenLoggedIn(int result, const char *error, rc_client_t *client, void *attempt) {
    loggedIn(result, error, client, attempt);
    if (result != RC_OK && result != RC_ABORTED)
        addNotice(std::string("RetroAchievements login failed: ") + (error ? error : rc_error_str(result)));
}

uint32_t newLogin() {
    // Start waiting for a login's result, ignoring any from before
    std::lock_guard<std::mutex> guard(showMutex);
    loginResult = RetroAchievements::LOGIN_BUSY;
    loginError.clear();
    return ++loginAttempt;
}

bool startClient() {
    // Create the client and its network thread the first time they're needed
    if (client) return true;
    client = rc_client_create(readMemory, serverCall);
    if (!client) return false;
    rc_client_set_event_handler(client, handleEvent);
    rc_client_set_hardcore_enabled(client, 0);
    rc_client_set_allow_background_memory_reads(client, 0);
    rc_client_set_get_time_millisecs_function(client, [](const rc_client_t *) -> rc_clock_t {
        return OSTicksToMilliseconds(OSGetSystemTime());
    });
    rc_client_enable_logging(client, RC_CLIENT_LOG_LEVEL_WARN, [](const char *message, const rc_client_t *) {
        OSReport("RetroAchievements: %s\n", message);
    });

    // Stay behind the UI thread, which is on the same core
    quit = abandon = false;
    worker = new WorkerThread(WorkerThread::CORE_2, runWorker);
    worker->setPriority(18);
    return true;
}

}

void RetroAchievements::setVersion(const std::string &version) {
    // Say which emulator this is, as the server asks for: a name and a version that's only numbers and dots, with the
    // commit added for builds that aren't releases
    bool release = version.size() > 1 && version[0] == 'v' &&
        version.find_first_not_of("0123456789.", 1) == std::string::npos;
    char clause[64];
    rc_client_get_user_agent_clause(nullptr, clause, sizeof(clause));
    userAgent = "Maelle/" + (release ? version.substr(1) : "0.0") + " (Wii U) " + clause;
    if (!release) userAgent += " build/" + version;
}

void RetroAchievements::login(const std::string &name, const std::string &password) {
    if (!startClient()) return;
    rc_client_logout(client);
    uint32_t attempt = newLogin();
    rc_client_begin_login_with_password(client, name.c_str(), password.c_str(), loggedIn, (void*)(uintptr_t)attempt);
}

RetroAchievements::LoginState RetroAchievements::loginState(std::string &error) {
    // Get how a login is going, taking the token when it's done
    std::lock_guard<std::mutex> guard(showMutex);
    if (loginResult == LOGIN_DONE) {
        user = loginUser;
        token = loginToken;
    }
    error = loginError;
    return loginResult;
}

void RetroAchievements::logout() {
    // Forget the user, or stop logging in
    closeGame();
    user.clear();
    token.clear();
    newLogin();
    {
        std::lock_guard<std::mutex> guard(showMutex);
        loginResult = LOGIN_NONE;
    }
    if (client) rc_client_logout(client);
}

void RetroAchievements::startGame(const std::string &path, bool gba) {
    if (!enabled || token.empty() || !startClient()) {
        closeGame();
        return;
    }

    // Reset the achievements if the same game was restarted, or let them finish loading
    if (gameActive.load() && path == gamePath) {
        int state = rc_client_get_load_game_state(client);
        std::lock_guard<std::mutex> guard(gameMutex);
        if (rc_client_is_game_loaded(client)) {
            rc_client_reset(client);
            return;
        }
        if (hashing || (state != RC_CLIENT_LOAD_GAME_STATE_NONE && state != RC_CLIENT_LOAD_GAME_STATE_DONE)) return;
    }

    // Log in if that wasn't done yet or didn't work last time; a game waits for a login that's still going
    closeGame();
    std::string error;
    if (!rc_client_get_user_info(client) && loginState(error) != LOGIN_BUSY) {
        uint32_t attempt = newLogin();
        rc_client_begin_login_with_token(client, user.c_str(), token.c_str(), tokenLoggedIn, (void*)(uintptr_t)attempt);
    }

    // Let the network thread hash the ROM, since it can take seconds
    {
        std::lock_guard<std::mutex> guard(gameMutex);
        gamePath = path;
        gameGba = gba;
        hashing = true;
    }
    gameActive.store(true);
    std::lock_guard<std::mutex> guard(workMutex);
    hashPath = path;
    hashGba = gba;
    workCond.notify_one();
}

void RetroAchievements::closeGame() {
    // Stop the game's achievements, and hashing or loading it
    gameActive.store(false);
    {
        std::lock_guard<std::mutex> guard(workMutex);
        hashPath.clear();
    }
    {
        std::lock_guard<std::mutex> guard(gameMutex);
        generation.store(generation.load() + 1);
        gamePath.clear();
        hashing = false;
        if (client) rc_client_unload_game(client);
    }
    std::lock_guard<std::mutex> guard(showMutex);
    notices.clear();
    trackers.clear();
    challenges.clear();
    progress.clear();
}

void RetroAchievements::frame(Core *core) {
    // Check the achievements, unless the DS firmware is running before it starts a GBA game or the other way around
    if (!gameActive.load() || core->gbaMode != gameGba) return;
    readCore = core;
    rc_client_do_frame(client);
}

void RetroAchievements::idle(Core *core) {
    // Keep the session alive and retry requests while there are no frames
    if (!gameActive.load() || core->gbaMode != gameGba) return;
    readCore = core;
    rc_client_idle(client);
}

std::vector<uint8_t> RetroAchievements::saveProgress() {
    std::vector<uint8_t> data;
    if (!gameActive.load() || !rc_client_is_game_loaded(client)) return data;
    data.resize(rc_client_progress_size(client));
    if (data.empty() || rc_client_serialize_progress_sized(client, data.data(), data.size()) != RC_OK) data.clear();
    return data;
}

void RetroAchievements::loadProgress(const std::vector<uint8_t> &progress) {
    // Restore the progress, or start over if the state has none or it can't be used, so none is kept from after the state
    if (!gameActive.load() || !rc_client_is_game_loaded(client)) return;
    if (progress.empty() || rc_client_deserialize_progress_sized(client, progress.data(), progress.size()) != RC_OK)
        rc_client_deserialize_progress_sized(client, nullptr, 0);
}

bool RetroAchievements::takeNotice(std::string &text) {
    std::lock_guard<std::mutex> guard(showMutex);
    if (notices.empty()) return false;
    text = notices.front();
    notices.pop_front();
    return true;
}

std::vector<std::string> RetroAchievements::indicators() {
    // List the leaderboard times and scores, measured progress and challenges that are going on
    std::vector<std::string> lines;
    std::lock_guard<std::mutex> guard(showMutex);
    for (auto &tracker : trackers) lines.push_back(tracker.second);
    if (!progress.empty()) lines.push_back(progress);
    for (auto &challenge : challenges) lines.push_back("Challenge: " + challenge.second);
    return lines;
}

bool RetroAchievements::list(std::string &title, std::vector<AchievementInfo> &achievements) {
    // Say why there's no list if there isn't one
    achievements.clear();
    std::string error;
    if (!enabled) title = "RetroAchievements is off.";
    else if (token.empty()) title = "You aren't logged in to RetroAchievements.";
    else if (!gameActive.load()) title = "RetroAchievements only works with DS, DSi and GBA games.";
    else if (!client || !rc_client_get_user_info(client))
        title = (loginState(error) == LOGIN_BUSY) ? "Still logging in to RetroAchievements." :
            "Logging in to RetroAchievements failed:\n" + error + "\nRestart the game to try again.";
    else if (!rc_client_is_game_loaded(client)) {
        std::lock_guard<std::mutex> guard(gameMutex);
        int state = rc_client_get_load_game_state(client);
        title = (hashing || (state != RC_CLIENT_LOAD_GAME_STATE_NONE && state != RC_CLIENT_LOAD_GAME_STATE_DONE)) ?
            "The achievements are still loading." : "There are no achievements for this ROM, or they couldn't be loaded.";
    }
    else if (!rc_client_has_achievements(client)) title = "There are no achievements for this ROM.";
    else {
        // Copy the list, moving the unlocked ones to its end
        rc_client_achievement_list_t *source = rc_client_create_achievement_list(client,
            RC_CLIENT_ACHIEVEMENT_CATEGORY_PROMOTED, RC_CLIENT_ACHIEVEMENT_LIST_GROUPING_LOCK_STATE);
        if (!source) {
            title = "There isn't enough memory for the list.";
            return false;
        }
        size_t unlocked = 0;
        for (uint32_t i = 0; i < source->num_buckets; i++) {
            for (uint32_t j = 0; j < source->buckets[i].num_achievements; j++) {
                const rc_client_achievement_t *entry = source->buckets[i].achievements[j];
                if (entry->id >= firstWarningId) continue;
                AchievementInfo info;
                info.title = entry->title;
                info.description = entry->description;
                info.progress = entry->measured_progress;
                info.points = entry->points;
                info.unlocked = entry->unlocked != RC_CLIENT_ACHIEVEMENT_UNLOCKED_NONE;
                info.supported = entry->bucket != RC_CLIENT_ACHIEVEMENT_BUCKET_UNSUPPORTED;
                unlocked += info.unlocked;
                achievements.push_back(info);
            }
        }
        rc_client_destroy_achievement_list(source);
        if (achievements.empty()) {
            title = "There are no achievements for this ROM.";
            return false;
        }
        std::stable_partition(achievements.begin(), achievements.end(), [](const AchievementInfo &a) { return !a.unlocked; });
        title = "Achievements (" + std::to_string(unlocked) + "/" + std::to_string(achievements.size()) + ")";
        return true;
    }
    return false;
}

void RetroAchievements::stop(bool closing) {
    if (!worker) return;
    if (!closing) closeGame();
    {
        std::lock_guard<std::mutex> guard(workMutex);
        quit = true;
        abandon = closing;
        deadline = Clock::now() + std::chrono::seconds(3);
        workCond.notify_one();
    }
    worker->join();
    delete worker;
    worker = nullptr;

    // The thread called back for every request, so nothing uses the client anymore; when the system is closing the app
    // it didn't, and the client is left as it is
    if (closing) return;
    rc_client_destroy(client);
    client = nullptr;
    std::lock_guard<std::mutex> guard(showMutex);
    loginResult = LOGIN_NONE;
}
