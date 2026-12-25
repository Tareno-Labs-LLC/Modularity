#ifndef TEXTURE_PREFETCH_H
#define TEXTURE_PREFETCH_H

#include <cstddef>
#include <memory>
#include <string>
#include <vector>

struct DecodedTexture;

// Reads and decodes texture files on worker threads, ahead of the render thread asking for
// them. Decoding is nearly all of a texture's load time, and the first frame of a scene needs
// every visible texture at once.
//
// Take() never waits for work that has not started: a queued file goes back to the caller to
// decode itself, so the render thread is always one of the workers.
class TexturePrefetcher {
public:
    TexturePrefetcher();
    ~TexturePrefetcher();
    TexturePrefetcher(const TexturePrefetcher&) = delete;
    TexturePrefetcher& operator=(const TexturePrefetcher&) = delete;

    void Queue(const std::vector<std::string>& paths);
    // True with the pixels when a worker decoded (or is decoding) this file.
    bool Take(const std::string& path, DecodedTexture& out);
    // Forgets everything queued or decoded. Files being decoded right now are dropped when done.
    void Clear();
    bool Empty() const;

private:
    struct State;
    std::shared_ptr<State> state;
};

#endif
