// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <algorithm>
#include <mutex>
#include <vector>
#include <cryptopp/aes.h>
#include <cryptopp/modes.h>
#include "common/archives.h"
#include "common/logging/log.h"
#include "core/file_sys/archive_artic.h"
#include "core/file_sys/archive_backend.h"
#include "core/file_sys/romfs_reader.h"
#include "core/hle/service/fs/fs_user.h"
#include "core/loader/loader.h"

SERIALIZE_EXPORT_IMPL(FileSys::DirectRomFSReader)

namespace FileSys {

std::size_t DirectRomFSReader::ReadFile(u64 offset, std::size_t length, u8* buffer) {
    if (offset >= data_size) {
        return 0;
    }
    length = static_cast<std::size_t>(std::min<u64>(length, data_size - offset));
    if (length == 0)
        return 0; // Crypto++ does not like zero size buffer

    const auto segments = BreakupRead(offset, length);
    std::size_t read_progress = 0;

    // Skip cache if the read is too big
    if (segments.size() == 1 && segments[0].second > cache_line_size) {
        length = file->ReadAtBytes(buffer, length, file_offset + offset);
        LOG_TRACE(Service_FS, "RomFS Cache SKIP: offset={}, length={}", offset, length);
        return length;
    }

    for (const auto& seg : segments) {
        std::size_t read_size = cache_line_size;
        u64 page = OffsetToPage(seg.first);
        std::array<u8, cache_line_size> line{};
        bool hit = false;
        {
            std::unique_lock<std::shared_mutex> write_guard(cache_mutex);
            if (cache.contains(page)) {
                auto cache_entry = cache.request(page);
                line = cache_entry.second;
                hit = true;
            }
        }
        if (!hit) {
            // Release cache_mutex while performing blocking/Range I/O so concurrent readers
            // never stall on pthread I/O.
            read_size = file->ReadAtBytes(line.data(), read_size, file_offset + page);
            if (read_size == cache_line_size) {
                std::unique_lock<std::shared_mutex> write_guard(cache_mutex);
                auto cache_entry = cache.request(page);
                cache_entry.second = line;
            }
            LOG_TRACE(Service_FS, "RomFS Cache MISS: page={}, length={}, into={}", page, seg.second,
                      (seg.first - page));
        } else {
            LOG_TRACE(Service_FS, "RomFS Cache HIT: page={}, length={}, into={}", page, seg.second,
                      (seg.first - page));
        }
        const std::size_t page_offset = static_cast<std::size_t>(seg.first - page);
        std::size_t copy_amount =
            (read_size > page_offset)
                ? std::min(page_offset + seg.second, read_size) - page_offset
                : 0;
        std::memcpy(buffer + read_progress, line.data() + page_offset, copy_amount);
        read_progress += copy_amount;
    }
    return read_progress;
}

bool DirectRomFSReader::AllowsCachedReads() const {
    return true;
}

bool DirectRomFSReader::CacheReady(u64 file_offset, std::size_t length) {
#ifdef __EMSCRIPTEN__
    // Always route RomFS reads through the RunAsync pthread worker on WebAssembly so
    // main-thread ARM11 emulation never requires Asyncify instrumentation or races with
    // concurrent LRU cache eviction between CacheReady() and ReadFile().
    (void)file_offset;
    (void)length;
    return false;
#else
    auto segments = BreakupRead(file_offset, length);
    if (segments.size() == 1 && segments[0].second > cache_line_size) {
        return false;
    } else {
        std::shared_lock<std::shared_mutex> read_guard(cache_mutex);
        for (const auto& seg : segments) {
            if (!cache.contains(OffsetToPage(seg.first)))
                return false;
        }
        return true;
    }
#endif
}

std::vector<std::pair<u64, std::size_t>> DirectRomFSReader::BreakupRead(u64 offset,
                                                                        std::size_t length) {

    std::vector<std::pair<u64, std::size_t>> ret;

    // Reads bigger than the cache line size will probably never hit again
    if (length > cache_line_size) {
        ret.push_back(std::make_pair(offset, length));
        return ret;
    }

    u64 curr_offset = offset;
    while (length) {
        u64 next_page = OffsetToPage(curr_offset + cache_line_size);
        std::size_t curr_page_len =
            static_cast<std::size_t>(std::min<u64>(length, next_page - curr_offset));
        ret.push_back(std::make_pair(curr_offset, curr_page_len));
        curr_offset = next_page;
        length -= curr_page_len;
    }
    return ret;
}

ArticRomFSReader::ArticRomFSReader(std::shared_ptr<Network::ArticBase::Client>& cli,
                                   bool is_update_romfs)
    : client(cli), cache(cli) {
    auto req = client->NewRequest("FSUSER_OpenFileDirectly");

    FileSys::Path archive(FileSys::LowPathType::Empty, {});
    std::vector<u8> fileVec(0xC);
    fileVec[0] = static_cast<u8>(is_update_romfs ? 5 : 0);
    FileSys::Path file(FileSys::LowPathType::Binary, fileVec);

    req.AddParameterS32(static_cast<s32>(Service::FS::ArchiveIdCode::SelfNCCH));

    auto archive_buf = ArticArchive::BuildFSPath(archive);
    req.AddParameterBuffer(archive_buf.data(), archive_buf.size());
    auto file_buf = ArticArchive::BuildFSPath(file);
    req.AddParameterBuffer(file_buf.data(), file_buf.size());

    req.AddParameterS32(1);
    req.AddParameterS32(0);

    auto resp = client->Send(req);

    if (!resp.has_value() || !resp->Succeeded()) {
        load_status = Loader::ResultStatus::Error;
        return;
    }
    if (resp->GetMethodResult() != 0) {
        load_status = Loader::ResultStatus::ErrorNotUsed;
        return;
    }

    auto handle_buf = resp->GetResponseBuffer(0);
    if (!handle_buf.has_value() || handle_buf->second != sizeof(s32)) {
        load_status = Loader::ResultStatus::Error;
        return;
    }

    romfs_handle = *reinterpret_cast<s32*>(handle_buf->first);

    req = client->NewRequest("FSFILE_GetSize");

    req.AddParameterS32(romfs_handle);

    resp = client->Send(req);

    if (!resp.has_value() || !resp->Succeeded()) {
        load_status = Loader::ResultStatus::Error;
        return;
    }
    if (resp->GetMethodResult() != 0) {
        load_status = Loader::ResultStatus::ErrorNotUsed;
        return;
    }

    auto size_buf = resp->GetResponseBuffer(0);
    if (!size_buf.has_value() || size_buf->second != sizeof(u64)) {
        load_status = Loader::ResultStatus::Error;
        return;
    }

    data_size = *reinterpret_cast<u64*>(size_buf->first);
    load_status = Loader::ResultStatus::Success;
}

ArticRomFSReader::~ArticRomFSReader() {
    if (romfs_handle != -1) {
        auto req = client->NewRequest("FSFILE_Close");
        req.AddParameterS32(romfs_handle);
        client->Send(req);
        romfs_handle = -1;
    }
}

std::size_t ArticRomFSReader::ReadFile(u64 offset, std::size_t length, u8* buffer) {
    if (offset >= data_size) {
        return 0;
    }
    length = static_cast<std::size_t>(std::min<u64>(length, data_size - offset));
    auto res = cache.Read(romfs_handle, static_cast<std::size_t>(offset), length, buffer);
    if (res.Failed())
        return 0;
    return res.Unwrap();
}

bool ArticRomFSReader::AllowsCachedReads() const {
    return true;
}

bool ArticRomFSReader::CacheReady(u64 file_offset, std::size_t length) {
    return cache.CacheReady(static_cast<std::size_t>(file_offset), length);
}

void ArticRomFSReader::CloseFile() {
    if (romfs_handle != -1) {
        auto req = client->NewRequest("FSFILE_Close");
        req.AddParameterS32(romfs_handle);
        client->Send(req);
        romfs_handle = -1;
    }
}

} // namespace FileSys
