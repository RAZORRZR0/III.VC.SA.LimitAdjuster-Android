// PC texture dictionaries (entries of IMG archives) -> one PNG per texture, for the converter (convert.py).
// Reads jobs from stdin, one per line: <img path> TAB <offset in sectors> TAB <size in sectors> TAB <output dir>.
// Writes <output dir>/<texture>.png and prints one line per texture:
//   <output dir> TAB <texture name> TAB <png file name> TAB <width> TAB <height> TAB <alpha 0|1|2> TAB <pixel hash>
// alpha: 0 opaque, 1 only fully clear or opaque pixels, 2 blended. Textures over the size limit (argv[1], default
// 1024) are halved until they fit; sides that are not a power of two are scaled down to one. Build: c++ -O2 -std=c++17 -I<modloader-android>/android txdpng.cpp -lz -o txdpng
#include "txd_convert.hpp"
#include <iostream>
#include <sstream>
#include <sys/stat.h>
#include <cstring>

// The game's GL rasters are a power of two on each side: a larger image overruns the raster when it is copied in.
static void to_pow2(txd::texture& t)
{
    auto down = [](int v) { int p = 1; while (p * 2 <= v) p *= 2; return p; };
    int w = down(t.width), h = down(t.height);
    if (w == t.width && h == t.height) return;
    std::vector<uint8_t> o(size_t(w) * h * 4);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x)
            memcpy(&o[(size_t(y) * w + x) * 4], &t.rgba[(size_t(y * t.height / h) * t.width + x * t.width / w) * 4], 4);
    t.rgba.swap(o); t.width = w; t.height = h;
}

static void halve(txd::texture& t)
{
    int w = std::max(1, t.width / 2), h = std::max(1, t.height / 2);
    std::vector<uint8_t> o(size_t(w) * h * 4);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x)
            for (int c = 0; c < 4; ++c)
            {
                int sum = 0, n = 0;
                for (int dy = 0; dy < 2; ++dy)
                    for (int dx = 0; dx < 2; ++dx)
                    {
                        int sx = std::min(t.width - 1, x * 2 + dx), sy = std::min(t.height - 1, y * 2 + dy);
                        sum += t.rgba[(size_t(sy) * t.width + sx) * 4 + c]; ++n;
                    }
                o[(size_t(y) * w + x) * 4 + c] = uint8_t(sum / n);
            }
    t.rgba.swap(o); t.width = w; t.height = h;
}

int main(int argc, char** argv)
{
    int maxdim = argc > 1 ? atoi(argv[1]) : 1024;
    std::string line;
    std::vector<uint8_t> buf;
    while (std::getline(std::cin, line))
    {
        std::istringstream in(line);
        std::string img, off, size, dir;
        if (!std::getline(in, img, '\t') || !std::getline(in, off, '\t') || !std::getline(in, size, '\t') || !std::getline(in, dir, '\t'))
            continue;
        FILE* f = fopen(img.c_str(), "rb");
        if (!f) { std::cerr << "cannot open " << img << "\n"; continue; }
        buf.resize(size_t(std::stoul(size)) * 2048);
        fseeko(f, off_t(std::stoull(off)) * 2048, SEEK_SET);
        buf.resize(fread(buf.data(), 1, buf.size(), f));
        fclose(f);
        mkdir(dir.c_str(), 0777);
        txd::convert(buf.data(), buf.size(),
            [&](txd::texture& t)
            {
                to_pow2(t);
                while (std::max(t.width, t.height) > maxdim) halve(t);
                bool clear = false, partial = false;
                uint64_t h = 1469598103934665603ull;
                for (size_t i = 0; i < t.rgba.size(); ++i)
                {
                    h = (h ^ t.rgba[i]) * 1099511628211ull;
                    if ((i & 3) == 3) { if (t.rgba[i] == 0) clear = true; else if (t.rgba[i] != 255) partial = true; }
                }
                std::string fn = t.name;
                for (auto& c : fn) if (!isalnum((unsigned char)c) && c != '_' && c != '-' && c != '.') c = '_';
                fn += ".png";
                if (!txd::write_png(dir + "/" + fn, t)) { std::cerr << "cannot write " << dir << "/" << fn << "\n"; return; }
                printf("%s\t%s\t%s\t%d\t%d\t%d\t%016llx\n", dir.c_str(), t.name.c_str(), fn.c_str(), t.width, t.height,
                       partial ? 2 : clear ? 1 : 0, (unsigned long long)(h ^ (uint64_t(t.width) << 32 | uint32_t(t.height))));
            },
            [&](const std::string& name, const std::string& why) { std::cerr << img << ": " << name << ": " << why << "\n"; });
        fflush(stdout);
    }
}
