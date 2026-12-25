#include "../../include/Textures/TexturePrefetch.h"
#include "../../include/Textures/Texture.h"
#include "../HardwareProfile.h"

#include <algorithm>
#include <condition_variable>
#include <deque>
#include <exception>
#include <mutex>
#include <thread>
#include <unordered_map>

struct TexturePrefetcher::State {
    enum class Phase { Queued, Decoding, Done };
    struct Entry {
        Phase phase = Phase::Queued;
        DecodedTexture pixels;
        bool dropped = false;       // written by the worker before phase becomes Done
    };

    std::mutex mutex;
    std::condition_variable changed;
    std::unordered_map<std::string, std::shared_ptr<Entry>> entries;
    std::deque<std::pair<std::string, std::shared_ptr<Entry>>> queue;
    size_t readyBytes = 0;
    size_t readyBudget = 0;
    unsigned workers = 0;
    bool stopping = false;

    static void Run(std::shared_ptr<State> s) {
        std::unique_lock<std::mutex> lock(s->mutex);
        while (true) {
            // Decoded pixels wait in RAM until the render thread uploads them.
            s->changed.wait(lock, [&] {
                return s->stopping || s->queue.empty() || s->readyBytes < s->readyBudget;
            });
            if (s->stopping || s->queue.empty()) break;
            auto job = std::move(s->queue.front());
            s->queue.pop_front();
            if (job.second->phase != Phase::Queued) continue;   // the render thread took it
            job.second->phase = Phase::Decoding;
            lock.unlock();
            DecodedTexture pixels;
            try {
                Texture::Decode(job.first, pixels);
            } catch (const std::exception&) {       // out of memory: the render thread tries itself
                pixels = DecodedTexture();
                job.second->dropped = true;
            }
            lock.lock();
            job.second->pixels = std::move(pixels);
            job.second->phase = Phase::Done;
            const auto it = s->entries.find(job.first);
            if (it != s->entries.end() && it->second == job.second) {
                s->readyBytes += job.second->pixels.byteSize();
            }
            s->changed.notify_all();
        }
        --s->workers;
        s->changed.notify_all();
    }
};

TexturePrefetcher::TexturePrefetcher() : state(std::make_shared<State>()) {}

TexturePrefetcher::~TexturePrefetcher() {
    std::unique_lock<std::mutex> lock(state->mutex);
    state->stopping = true;
    state->queue.clear();
    state->entries.clear();
    state->changed.notify_all();
    // Workers use the asset source, which does not outlive the engine.
    state->changed.wait(lock, [&] { return state->workers == 0; });
}

void TexturePrefetcher::Queue(const std::vector<std::string>& paths) {
    std::lock_guard<std::mutex> lock(state->mutex);
    for (const std::string& path : paths) {
        if (path.empty() || state->entries.count(path)) continue;
        auto entry = std::make_shared<State::Entry>();
        state->entries.emplace(path, entry);
        state->queue.emplace_back(path, std::move(entry));
    }
    if (state->queue.empty()) return;

    // A 4K image needs roughly 200 MB while it is decoded and halved, so memory limits the
    // worker count as much as the CPU does.
    const unsigned long long availableMB = Modularity::HardwareProfile::AvailableMemoryMB();
    const size_t threads = std::max(1u, std::thread::hardware_concurrency());
    const size_t byMemory = availableMB > 0 ? static_cast<size_t>(availableMB / 400) : 2;
    const size_t limit = std::clamp<size_t>(std::min(threads > 1 ? threads - 1 : 1, byMemory), 1, 12);
    const size_t budgetMB = availableMB > 0 ? static_cast<size_t>(availableMB / 6) : 128;
    state->readyBudget = std::clamp<size_t>(budgetMB, 64, 512) * 1024 * 1024;
    const size_t wanted = std::min(limit, state->queue.size());
    while (state->workers < wanted) {
        ++state->workers;
        try {
            std::thread(&State::Run, state).detach();
        } catch (...) {
            --state->workers;   // no thread to be had: the render thread decodes as before
            break;
        }
    }
    state->changed.notify_all();
}

bool TexturePrefetcher::Take(const std::string& path, DecodedTexture& out) {
    std::unique_lock<std::mutex> lock(state->mutex);
    const auto it = state->entries.find(path);
    if (it == state->entries.end()) return false;
    const std::shared_ptr<State::Entry> entry = it->second;
    if (entry->phase == State::Phase::Queued) {
        entry->phase = State::Phase::Done;      // makes the workers skip it
        state->entries.erase(it);
        return false;
    }
    state->changed.wait(lock, [&] { return entry->phase == State::Phase::Done; });
    out = std::move(entry->pixels);
    const auto current = state->entries.find(path);
    if (current != state->entries.end() && current->second == entry) {
        state->readyBytes -= std::min(state->readyBytes, out.byteSize());
        state->entries.erase(current);
    }
    state->changed.notify_all();
    return !entry->dropped;
}

void TexturePrefetcher::Clear() {
    std::lock_guard<std::mutex> lock(state->mutex);
    state->queue.clear();
    state->entries.clear();
    state->readyBytes = 0;
    state->changed.notify_all();
}

bool TexturePrefetcher::Empty() const {
    std::lock_guard<std::mutex> lock(state->mutex);
    return state->entries.empty();
}
