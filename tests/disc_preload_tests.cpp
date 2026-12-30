#include "disc_preload.hpp"
#include <chrono>
#include <iostream>
#include <stdexcept>

int main() {
    using namespace std::chrono_literals;
    const auto path = std::filesystem::temp_directory_path() /
        ("vcs-preload-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".AT3");
    try {
        std::vector<std::uint8_t> expected(1024 * 1024 + 17);
        for (std::size_t i = 0; i < expected.size(); ++i) expected[i] = static_cast<std::uint8_t>(i * 17);
        {
            std::ofstream out(path, std::ios::binary);
            if (!out.write(reinterpret_cast<const char *>(expected.data()), expected.size()))
                throw std::runtime_error("failed to create disc fixture");
        }
        std::shared_ptr<vcs::DiscPreload::Snapshot> image;
        {
            vcs::DiscPreload cache(expected.size() * 2 + 1);
            if (cache.request("DATA.BIN", 1) || cache.request(path, 0))
                throw std::runtime_error("unexpected preload of excluded file");
            // Radio files are queued FIFO. The second publication proves the
            // worker has already processed the deliberately short first read.
            const auto truncated = cache.request(path, expected.size() + 1);
            image = cache.request(path, expected.size());
            if (!image || !truncated || cache.request(path, 1))
                throw std::runtime_error("incorrect preload budget");
            const auto deadline = std::chrono::steady_clock::now() + 5s;
            while (!image->ready.load() && std::chrono::steady_clock::now() < deadline)
                std::this_thread::sleep_for(1ms);
            if (!image->ready.load() || truncated->ready.load()) throw std::runtime_error("incorrect publication");
        }
        if (image->bytes != expected) throw std::runtime_error("disc bytes changed");
        std::filesystem::remove(path);
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        std::filesystem::remove(path);
        return 1;
    }
}
