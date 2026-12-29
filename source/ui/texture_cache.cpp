// ============================================================================
// DangoPlayer Switch — Texture & Poster Image Cache Implementation
// ============================================================================

#include "ui/texture_cache.h"
#include "network/http_client.h"
#include "utils/logger.h"
#include <SDL2/SDL_image.h>
#include <sys/stat.h>
#include <dirent.h>
#include <unistd.h>
#include <cstdio>
#include <cstring>
#include <chrono>

static const char* CACHE_DIR = "sdmc:/switch/PassionWiiStreaming/cache";

static bool IsValidImageFile(const std::string& path) {
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return false;
    unsigned char hdr[12] = {0};
    size_t n = fread(hdr, 1, sizeof(hdr), f);
    fclose(f);
    if (n < 4) return false;

    // JPEG (FF D8)
    if (hdr[0] == 0xFF && hdr[1] == 0xD8) return true;
    // PNG (89 50 4E 47)
    if (hdr[0] == 0x89 && hdr[1] == 0x50 && hdr[2] == 0x4E && hdr[3] == 0x47) return true;
    // GIF (GIF8)
    if (hdr[0] == 'G' && hdr[1] == 'I' && hdr[2] == 'F' && hdr[3] == '8') return true;
    // BMP (BM)
    if (hdr[0] == 'B' && hdr[1] == 'M') return true;
    // WebP (RIFF....WEBP)
    if (n >= 12 && memcmp(hdr, "RIFF", 4) == 0 && memcmp(hdr + 8, "WEBP", 4) == 0) return true;

    return false;
}

TextureCache& TextureCache::Instance() {
    static TextureCache instance;
    return instance;
}

TextureCache::TextureCache() {
    Initialize();
}

TextureCache::~TextureCache() {
    Shutdown();
}

void TextureCache::Initialize() {
    mkdir("sdmc:/switch", 0777);
    mkdir("sdmc:/switch/PassionWiiStreaming", 0777);
    mkdir(CACHE_DIR, 0777);

    if (!workerRunning) {
        workerRunning = true;
        workerThread = std::thread(&TextureCache::WorkerLoop, this);
    }
}

void TextureCache::Shutdown() {
    if (workerRunning) {
        workerRunning = false;
        if (workerThread.joinable()) {
            workerThread.join();
        }
    }
    ClearRamCache();
}

uint32_t TextureCache::HashUrl(const std::string& url) const {
    uint32_t hash = 2166136261u;
    for (char c : url) {
        hash ^= (uint8_t)c;
        hash *= 16777619u;
    }
    return hash;
}

std::string TextureCache::GetCacheFilePath(const std::string& url) const {
    char buf[128];
    snprintf(buf, sizeof(buf), "%s/p_%08x.png", CACHE_DIR, HashUrl(url));
    return std::string(buf);
}

void TextureCache::ClearRamCache() {
    for (auto& pair : textureMap) {
        if (pair.second) {
            SDL_DestroyTexture(pair.second);
        }
    }
    textureMap.clear();
    lruList.clear();
}

void TextureCache::ClearDiskCache() {
    ClearRamCache();
    {
        std::lock_guard<std::mutex> lock(queueMutex);
        while (!downloadQueue.empty()) downloadQueue.pop();
        pendingUrls.clear();
    }

    DIR* dir = opendir(CACHE_DIR);
    if (!dir) return;

    int removed = 0;
    struct dirent* ent = nullptr;
    while ((ent = readdir(dir)) != nullptr) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        std::string fullPath = std::string(CACHE_DIR) + "/" + ent->d_name;
        if (remove(fullPath.c_str()) == 0) {
            removed++;
        }
    }
    closedir(dir);
    Logger::Info("TextureCache: Cleared %d cached poster files from SD", removed);
}

SDL_Texture* TextureCache::GetTexture(SDL_Renderer* renderer, const std::string& imageUrl) {
    if (imageUrl.empty() || !renderer) return nullptr;

    // 1. Check RAM cache
    auto it = textureMap.find(imageUrl);
    if (it != textureMap.end()) {
        // Promote to front of LRU
        lruList.remove(imageUrl);
        lruList.push_front(imageUrl);
        return it->second;
    }

    // 2. Check if cached on SD card
    std::string localPath = GetCacheFilePath(imageUrl);
    struct stat st;
    if (stat(localPath.c_str(), &st) == 0 && st.st_size > 128) {
        // Load texture into RAM
        SDL_Texture* tex = IMG_LoadTexture(renderer, localPath.c_str());
        if (tex) {
            // Evict oldest texture if limit exceeded
            if (textureMap.size() >= MAX_RAM_TEXTURES && !lruList.empty()) {
                std::string oldest = lruList.back();
                lruList.pop_back();
                auto oldIt = textureMap.find(oldest);
                if (oldIt != textureMap.end()) {
                    if (oldIt->second) SDL_DestroyTexture(oldIt->second);
                    textureMap.erase(oldIt);
                }
            }

            textureMap[imageUrl] = tex;
            lruList.push_front(imageUrl);
            return tex;
        } else {
            // Remove corrupt or HTML error file so it does not stay permanently broken
            remove(localPath.c_str());
        }
    }

    // 3. Not on SD: Queue background download if remote HTTP
    if (imageUrl.rfind("http://", 0) == 0 || imageUrl.rfind("https://", 0) == 0) {
        std::lock_guard<std::mutex> lock(queueMutex);
        if (pendingUrls.find(imageUrl) == pendingUrls.end()) {
            pendingUrls.insert(imageUrl);
            downloadQueue.push(imageUrl);
        }
    }

    return nullptr;
}

void TextureCache::WorkerLoop() {
    Logger::Info("TextureCache: Background poster downloader thread started");

    while (workerRunning) {
        std::string targetUrl;
        {
            std::lock_guard<std::mutex> lock(queueMutex);
            if (!downloadQueue.empty()) {
                targetUrl = downloadQueue.front();
                downloadQueue.pop();
            }
        }

        if (targetUrl.empty()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            continue;
        }

        std::string destPath = GetCacheFilePath(targetUrl);
        struct stat st;
        if (stat(destPath.c_str(), &st) != 0 || st.st_size < 128) {
            if (HttpClient::DownloadFile(targetUrl, destPath, nullptr, 15)) {
                if (!IsValidImageFile(destPath)) {
                    // Reject non-image HTML/error responses so cache stays clean
                    remove(destPath.c_str());
                }
            }
        }

        {
            std::lock_guard<std::mutex> lock(queueMutex);
            pendingUrls.erase(targetUrl);
        }

        // Slight throttle between network image downloads to prevent network congestion
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }

    Logger::Info("TextureCache: Background worker thread stopped");
}
