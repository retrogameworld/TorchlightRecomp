// xexinfo: loads a XEX with XenonUtils, prints its sections and some code
// statistics, and optionally writes the decrypted/decompressed image to disk.
// Usage: xexinfo <default.xex> [image_out.bin]
#include <cstdio>
#include <cstdint>
#include <fstream>
#include <vector>
#include <file.h>
#include <image.h>

static uint32_t be32(const uint8_t* p) { return (p[0] << 24) | (p[1] << 16) | (p[2] << 8) | p[3]; }

int main(int argc, char** argv)
{
    if (argc < 2) { printf("Usage: xexinfo <default.xex> [image_out.bin]\n"); return 1; }
    const auto file = LoadFile(argv[1]);
    auto image = Image::ParseImage(file.data(), file.size());
    printf("base 0x%zX size 0x%X entry 0x%zX\n", image.base, image.size, image.entry_point);

    size_t codeBytes = 0, bctr = 0, mtctr = 0, bctrl = 0, blr = 0;
    for (const auto& s : image.sections)
    {
        printf("  section %-8.*s 0x%08zX size 0x%08X flags %u\n", (int)s.name.size(), s.name.data(), s.base, s.size, s.flags);
        if (!(s.flags & SectionFlags_Code)) continue;
        codeBytes += s.size;
        for (uint32_t i = 0; i + 4 <= s.size; i += 4)
        {
            uint32_t w = be32(s.data + i);
            if (w == 0x4E800420) bctr++;
            else if (w == 0x4E800421) bctrl++;
            else if (w == 0x4E800020) blr++;
            else if ((w & 0xFC1FFFFF) == 0x7C0903A6) mtctr++;
        }
    }
    printf("code bytes 0x%zX (%zu instructions)\n", codeBytes, codeBytes / 4);
    printf("blr %zu  bctr %zu  bctrl %zu  mtctr %zu\n", blr, bctr, bctrl, mtctr);

    if (const Section* pdata = image.Find(".pdata"))
        printf(".pdata entries (functions with unwind info): %u\n", pdata->size / 8);

    if (argc >= 3)
    {
        std::ofstream out(argv[2], std::ios::binary);
        out.write((const char*)image.data.get(), image.size);
        printf("wrote image to %s\n", argv[2]);
    }
    return 0;
}
