#include "ACATA_IO_CHD.h"
#include "common/StringUtil.h"
#include "common/Console.h"
#include "common/Threading.h"
#include <algorithm>
#include <atomic>
#include <cstring>

namespace
{
    std::atomic<bool> s_readahead{false};
    constexpr u32 READAHEAD_BYTES = 512 * 1024;
}

void ChdImage::SetReadahead(bool on)
{
    s_readahead.store(on, std::memory_order_relaxed);
}

void ACATA::SetChdReadahead(bool on)
{
    ChdImage::SetReadahead(on);
}

ChdImage::ChdImage() = default;

ChdImage::~ChdImage()
{
    Close();
}

bool ChdImage::Open(const std::string& path, std::string* why)
{
    Close();

    chd_error err = chd_open(path.c_str(), CHD_OPEN_READ, nullptr, &m_chd);

    if (err != CHDERR_NONE) {
        m_chd = nullptr;
        Console.ErrorFmt("{} failed to open CHD: {}", __FUNCTION__, chd_error_string(err));
        if (why)
            *why = chd_error_string(err);
        return false;
    }

    const chd_header* hdr = chd_get_header(m_chd);

    m_hunkSize = hdr->hunkbytes;

    switch (hdr->unitbytes)
    {
        case 2048:
            m_type = ACMEDIATYPE::ACDVD;
            break;

        case 512:
            m_type = ACMEDIATYPE::ACHDD;
            break;

        default:
            m_type = ACMEDIATYPE::ACUNK;
            break;
    }

    m_unitBytes = hdr->unitbytes;
    m_totalUnits = hdr->logicalbytes / hdr->unitbytes;

    // CD units are raw frames; find where the 2048-byte payload sits (DVD/HDD keep it at 0).
    if (m_unitBytes == 2352 || m_unitBytes == 2448)
        m_frameDataOffset = DetectCdDataOffset();

    m_hunkBuffer.resize(m_hunkSize);
    m_hunkCount = hdr->totalhunks;

    if (s_readahead.load(std::memory_order_relaxed) && m_hunkSize && m_hunkCount)
    {
        if (chd_open(path.c_str(), CHD_OPEN_READ, nullptr, &m_workerChd) == CHDERR_NONE)
        {
            m_window = std::max<u32>(4, READAHEAD_BYTES / m_hunkSize);
            m_capacity = m_window * 3;
            m_sideBuffer.resize(m_hunkSize);
            m_stop = false;
            m_worker = std::thread(&ChdImage::WorkerMain, this);
            Console.WriteLnFmt("CHD: read-ahead on, {} hunks of {} bytes", m_window, m_hunkSize);
        }
        else
        {
            m_workerChd = nullptr;
            Console.Warning("CHD: read-ahead off, the second handle did not open");
        }
    }

    DevCon.WriteLnFmt("{}: opened ok (unit {}, data offset {})", __FUNCTION__, m_unitBytes, m_frameDataOffset);
    return true;
}

void ChdImage::Close()
{
    StopWorker();

    if (m_chd)
    {
        chd_close(m_chd);
        m_chd = nullptr;
    }

    m_hunkBuffer.clear();

    m_cachedHunk = UINT32_MAX;

    m_writes.Close();

    m_hunkSize = 0;
    m_unitBytes = 0;
    m_frameDataOffset = 0;
    m_totalUnits = 0;

    m_type = ACMEDIATYPE::ACUNK;
}

bool ChdImage::IsOpen() const
{
    return m_chd != nullptr;
}

ACMEDIATYPE ChdImage::GetType() const
{
    return m_type;
}

u32 ChdImage::GetSectorSize() const
{
    // MAME CD CHDs: libchdr CD codecs already extract user data (2048) from raw sectors
    if (m_unitBytes == 2448 || m_unitBytes == 2352)
        return 2048;
    return m_unitBytes;
}

u64 ChdImage::GetSectorCount() const
{
    return m_totalUnits;
}

// CHD metadata gives the CD track format. Raw sectors (MODE1_RAW/MODE2_RAW) keep the
// sync + header before the 2048-byte data (offset 16/24); plain MODE1/MODE2 store just
// the 2048 data at offset 0 (like an ISO).
u32 ChdImage::DetectCdDataOffset()
{
    char meta[256] = {};
    u32 len = 0;
    if (chd_get_metadata(m_chd, CDROM_TRACK_METADATA2_TAG, 0,
                         meta, sizeof(meta), &len, nullptr, nullptr) != CHDERR_NONE &&
        chd_get_metadata(m_chd, CDROM_TRACK_METADATA_TAG, 0,
                         meta, sizeof(meta), &len, nullptr, nullptr) != CHDERR_NONE)
        return 0;

    // Match the track type (" TYPE:"), not the pregap type ("PGTYPE:").
    if (std::strstr(meta, " TYPE:MODE2_RAW"))
        return 24;
    if (std::strstr(meta, " TYPE:MODE1_RAW"))
        return 16;
    return 0;
}

bool ChdImage::ReadHunk(u32 hunk)
{
    if (hunk == m_cachedHunk)
        return true;

    if (m_worker.joinable())
        return FetchHunk(hunk);

    chd_error err =
        chd_read(m_chd,
                 hunk,
                 m_hunkBuffer.data());

    if (err != CHDERR_NONE)
        return false;

    m_cachedHunk = hunk;
    return true;
}

bool ChdImage::ReadSector(u64 lba, void* buffer)
{
    if (!m_chd)
        return false;

    if (lba >= m_totalUnits)
        return false;

    const u64 byteOffset = lba * m_unitBytes;

    const u32 hunk =
        static_cast<u32>(byteOffset / m_hunkSize);

    const u32 offset =
        static_cast<u32>(byteOffset % m_hunkSize);

    if ((offset + m_unitBytes) > m_hunkSize)
        return false;

    if (!ReadHunk(hunk))
        return false;

    if (m_unitBytes == 2448 || m_unitBytes == 2352)
    {
        std::memcpy(buffer, m_hunkBuffer.data() + offset + m_frameDataOffset, 2048);
    }
    else
    {
        std::memcpy(buffer, m_hunkBuffer.data() + offset, m_unitBytes);
        // ARMSX2: the sector as the game last wrote it, when it has (ChdWrites).
        m_writes.Apply(lba, 1, static_cast<u8*>(buffer));
    }

    return true;
}

void ChdImage::OpenWrites(const std::string& path)
{
    const chd_header* hdr = m_chd ? chd_get_header(m_chd) : nullptr;
    if (!hdr || path.empty() || m_type != ACMEDIATYPE::ACHDD)
        return;
    m_writes.Open(path, hdr->sha1, hdr->logicalbytes, m_unitBytes);
}

bool ChdImage::WriteSectors(u64 lba, u32 count, const void* buffer)
{
    return m_chd && m_writes.Write(lba, count, static_cast<const u8*>(buffer));
}

bool ChdImage::ReadSectors(u64 lba,
                           u32 count,
                           void* buffer)
{
    u8* dst = static_cast<u8*>(buffer);
    const u32 outBytes = (m_unitBytes == 2448 || m_unitBytes == 2352) ? 2048 : m_unitBytes;

    if (m_worker.joinable() && count && m_hunkSize && lba < m_totalUnits)
    {
        const u64 end = std::min<u64>(lba + count, m_totalUnits);
        std::lock_guard lock(m_mutex);
        Request(static_cast<u32>(lba * m_unitBytes / m_hunkSize), static_cast<u32>((end * m_unitBytes - 1) / m_hunkSize));
    }

    for (u32 i = 0; i < count; i++)
    {
        if (!ReadSector(lba + i,
                        dst + (i * outBytes)))
        {
            return false;
        }
    }

    return true;
}

// The read-ahead. One mutex guards the slots; a slot is claimed (in m_slots, not ready) by the
// thread decompressing it, so a hunk is never decompressed twice, and only ready slots outside
// the read in progress are evicted. Each thread decompresses through its own chd_file.

// Under m_mutex: the read in progress covers [first, last]; the worker fills the window after it.
void ChdImage::Request(u32 first, u32 last)
{
    if (first == m_reqFirst && last == m_reqLast)
        return;
    m_reqFirst = first;
    m_reqLast = last;
    m_wantEnd = static_cast<u32>(std::min<u64>(static_cast<u64>(last) + 1 + m_window, m_hunkCount));
    m_scan = first;
    m_wake.notify_one();
}

// Under m_mutex: a slot for [hunk], not ready, reusing an evicted slot's buffer when one goes.
ChdImage::Slot& ChdImage::Claim(u32 hunk)
{
    std::vector<u8> spare;
    if (m_slots.size() >= m_capacity)
    {
        // The oldest ready slot behind the read, else the oldest ready one past the window.
        auto victim = m_slots.end();
        bool behind = false;
        for (auto it = m_slots.begin(); it != m_slots.end(); ++it)
        {
            const u32 h = it->first;
            if (!it->second.ready || (h >= m_reqFirst && h < m_wantEnd))
                continue;
            const bool b = h < m_reqFirst;
            if (victim == m_slots.end() || (b && !behind) || (b == behind && it->second.used < victim->second.used))
            {
                victim = it;
                behind = b;
            }
        }
        if (victim != m_slots.end())
        {
            spare.swap(victim->second.data);
            m_slots.erase(victim);
        }
    }
    Slot& slot = m_slots[hunk];
    slot.data.swap(spare);
    slot.ready = false;
    return slot;
}

// Under m_mutex: the claimed [hunk] decompressed into [buffer] (which gets the slot's old one
// back), or dropped when it failed, for the reader to try and report.
void ChdImage::Publish(u32 hunk, std::vector<u8>& buffer, bool ok)
{
    auto it = m_slots.find(hunk);
    if (it != m_slots.end())
    {
        if (ok)
        {
            it->second.data.swap(buffer);
            it->second.ready = true;
            it->second.used = ++m_tick;
        }
        else
        {
            m_slots.erase(it);
        }
    }
    buffer.resize(m_hunkSize);
    m_done.notify_all();
}

bool ChdImage::FetchHunk(u32 hunk)
{
    std::unique_lock lock(m_mutex);
    if (hunk < m_reqFirst || hunk > m_reqLast)
        Request(hunk, hunk);

    for (;;)
    {
        auto it = m_slots.find(hunk);
        if (it != m_slots.end() && it->second.ready)
        {
            std::memcpy(m_hunkBuffer.data(), it->second.data.data(), m_hunkSize);
            it->second.used = ++m_tick;
            m_cachedHunk = hunk;
            return true;
        }

        if (it == m_slots.end())
        {
            Claim(hunk);
            lock.unlock();
            const bool ok = chd_read(m_chd, hunk, m_hunkBuffer.data()) == CHDERR_NONE;
            lock.lock();
            std::vector<u8> copy(m_hunkBuffer.begin(), m_hunkBuffer.end());
            Publish(hunk, copy, ok);
            if (!ok)
                return false;
            m_cachedHunk = hunk;
            return true;
        }

        // The worker has it: decompress a later hunk of this read meanwhile, else wait.
        u32 other = hunk + 1;
        while (other <= m_reqLast && m_slots.count(other))
            other++;
        if (other <= m_reqLast)
        {
            Claim(other);
            lock.unlock();
            const bool ok = chd_read(m_chd, other, m_sideBuffer.data()) == CHDERR_NONE;
            lock.lock();
            Publish(other, m_sideBuffer, ok);
            continue;
        }
        m_done.wait(lock);
    }
}

void ChdImage::WorkerMain()
{
    Threading::SetNameOfCurrentThread("CHD Read-ahead");
    std::vector<u8> buffer(m_hunkSize);
    std::unique_lock lock(m_mutex);
    while (!m_stop)
    {
        while (m_scan < m_wantEnd && m_slots.count(m_scan))
            m_scan++;
        if (m_scan >= m_wantEnd)
        {
            m_wake.wait(lock);
            continue;
        }
        const u32 hunk = m_scan++;
        Claim(hunk);
        lock.unlock();
        const bool ok = chd_read(m_workerChd, hunk, buffer.data()) == CHDERR_NONE;
        lock.lock();
        Publish(hunk, buffer, ok);
    }
}

void ChdImage::StopWorker()
{
    if (m_worker.joinable())
    {
        {
            std::lock_guard lock(m_mutex);
            m_stop = true;
        }
        m_wake.notify_one();
        m_worker.join();
    }
    if (m_workerChd)
    {
        chd_close(m_workerChd);
        m_workerChd = nullptr;
    }
    m_slots.clear();
    m_sideBuffer.clear();
    m_reqFirst = 1;
    m_reqLast = 0;
    m_wantEnd = 0;
    m_scan = 0;
    m_window = 0;
    m_capacity = 0;
}

bool ChdImage::IsChdFileName(const std::string& path)
{
	return StringUtil::compareNoCase(Path::GetExtension(path), "chd");
}
