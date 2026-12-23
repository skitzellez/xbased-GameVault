// SPDX-License-Identifier: BSD-2-Clause
// Copyright © 2021 Billy Laws

#include <initializer_list>
#include <cstdint>
#include <errno.h>
#include <sys/stat.h>
#include <sys/mman.h>
#include <fcntl.h>
#include <unistd.h>
#include <link.h>
#include <elf.h>
#include "elf_soname_patcher.h"

bool elf_soname_patch(const char *libPath, int targetFd, const char *sonamePatch) {
    struct stat libStat{};
    if (stat(libPath, &libStat))
        return false;

    if (ftruncate(targetFd, libStat.st_size) == -1)
        return false;

    // Map the memory so we can read our elf into it
    // (xbased: MAP_FAILED checked, the descriptor closed and the mapping
    // unmapped on every way out, the file read whole however read() splits it)
    auto mapped{mmap(nullptr, libStat.st_size, PROT_READ | PROT_WRITE, MAP_SHARED, targetFd, 0)};
    if (mapped == MAP_FAILED)
        return false;
    auto mappedLib{reinterpret_cast<uint8_t *>(mapped)};
    const size_t size{static_cast<size_t>(libStat.st_size)};

    int libFd{open(libPath, O_RDONLY | O_CLOEXEC)};
    if (libFd < 0) {
        munmap(mapped, size);
        return false;
    }

    // Read lib elf into target file
    size_t got{};
    while (got < size) {
        ssize_t n{read(libFd, mappedLib + got, size - got)};
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            break;
        got += static_cast<size_t>(n);
    }

    // No longer needed
    close(libFd);
    if (got != size || size < sizeof(ElfW(Ehdr))) {
        munmap(mapped, size);
        return false;
    }

    bool patched{false};
    auto eHdr{reinterpret_cast<ElfW(Ehdr) *>(mappedLib)};
    if (eHdr->e_shoff + static_cast<size_t>(eHdr->e_shnum) * sizeof(ElfW(Shdr)) > size) {
        munmap(mapped, size);
        return false;
    }
    auto sHdrEntries{reinterpret_cast<ElfW(Shdr) *>(mappedLib + eHdr->e_shoff)};

    // Iterate over section headers to find the .dynamic section
    for (ElfW(Half) i{}; i < eHdr->e_shnum && !patched; i++) {
        auto &sHdr{sHdrEntries[i]};
        if (sHdr.sh_type == SHT_DYNAMIC && sHdr.sh_entsize && sHdr.sh_link < eHdr->e_shnum) {
            auto strTab{reinterpret_cast<char *>(mappedLib + sHdrEntries[sHdr.sh_link].sh_offset)};
            auto dynHdrEntries{reinterpret_cast<ElfW(Dyn) *>(mappedLib + sHdr.sh_offset)};

            // Iterate over .dynamic entries to find DT_SONAME
            for (ElfW(Xword) k{}; k < (sHdr.sh_size / sHdr.sh_entsize); k++) {
                auto &dynHdrEntry{dynHdrEntries[k]};
                if (dynHdrEntry.d_tag == DT_SONAME) {
                    char *soname{strTab + dynHdrEntry.d_un.d_val};

                    // Partially replace the old soname with the soname patch
                    size_t charIdx{};
                    for (; soname[charIdx] != 0 && sonamePatch[charIdx] != 0; charIdx++)
                        soname[charIdx] = sonamePatch[charIdx];

                    patched = true;
                    break;
                }
            }
        }
    }

    munmap(mapped, size);
    return patched;
}
