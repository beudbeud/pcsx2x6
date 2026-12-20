#pragma once

#include "common/ARCADE.h"
#include "ACATA.h"
#include "ACATA_IO_WRITES.h"
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

extern "C"
{
#include <libchdr/chd.h>
}

class ChdImage
{
public:

    ChdImage();
    ~ChdImage();

    ChdImage(const ChdImage&) = delete;
    ChdImage& operator=(const ChdImage&) = delete;

    bool Open(const std::string& path, std::string* why = nullptr); // why: the reason it failed
    void Close();

    bool IsOpen() const;

    ACMEDIATYPE GetType() const;
    u32 GetSectorSize() const;
    u64 GetSectorCount() const;

    bool ReadSector(u64 lba, void* buffer);
    bool ReadSectors(u64 lba, u32 count, void* buffer);

    // ARMSX2: a hard drive's writes, which the CHD cannot take, kept in [path] and read back over it
    // (ChdWrites). After Open().
    void OpenWrites(const std::string& path);
    bool WriteSectors(u64 lba, u32 count, const void* buffer);
    
    static bool IsChdFileName(const std::string& path);

    // Read-ahead: a second thread, with its own handle on the file, decompresses the hunks
    // that follow the last read, so the emulation thread finds them ready. Taken at Open().
    static void SetReadahead(bool on);

private:
    struct Slot
    {
        std::vector<u8> data;
        u64 used = 0;
        bool ready = false; // false: a thread is decompressing it
    };

    bool ReadHunk(u32 hunk);
    bool FetchHunk(u32 hunk);
    void Request(u32 first, u32 last);
    Slot& Claim(u32 hunk);
    void Publish(u32 hunk, std::vector<u8>& buffer, bool ok);
    void WorkerMain();
    void StopWorker();
    u32 DetectCdDataOffset();

    chd_file* m_chd = nullptr;

    ACMEDIATYPE m_type = ACMEDIATYPE::ACUNK;

    u32 m_hunkSize = 0;
    u32 m_unitBytes = 0;
    u32 m_frameDataOffset = 0;  // where the 2048-byte payload sits inside a raw CD frame

    u64 m_totalUnits = 0;

    std::vector<u8> m_hunkBuffer;

    u32 m_cachedHunk = UINT32_MAX;

    chd_file* m_workerChd = nullptr;
    std::thread m_worker;
    std::mutex m_mutex;
    std::condition_variable m_wake;  // the worker: a new request, or stop
    std::condition_variable m_done;  // the reader: a hunk was published
    std::unordered_map<u32, Slot> m_slots;
    std::vector<u8> m_sideBuffer;
    u32 m_hunkCount = 0;
    u32 m_window = 0;   // hunks decompressed ahead of a request
    u32 m_capacity = 0; // hunks kept
    u32 m_reqFirst = 1, m_reqLast = 0; // the hunks of the read in progress
    u32 m_wantEnd = 0;  // the worker fills [m_reqFirst, m_wantEnd)
    u32 m_scan = 0;     // the worker's next candidate
    u64 m_tick = 0;
    bool m_stop = false;

    ChdWrites m_writes;
};

extern ChdImage CHD;
