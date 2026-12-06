#pragma once
// Writing the HFS+ journal (stage 7). Format as macOS writes it (xnu vfs_journal.c, checked
// against volumes written by macOS, docs/lab_images.md):
//   - journal header and block lists in the byte order of the existing header (little-endian
//     for a journal we initialize);
//   - one transaction = one or more block lists; each list: block_list_header (max_blocks =
//     blhdr_size / 16 - 1, num_blocks incl. binfo[0], bytes_used, checksum of the first 32
//     bytes, flags CHECK_CHECKSUMS, FIRST_HEADER on the first list of the transaction),
//     binfo[0] = {bnum 0, bsize 0, sequence number}, then block_info {bnum in jhdr_size units
//     from the volume start, bsize, checksum of the data}; the data follows the header;
//   - the circular buffer is [jhdr_size, size); lists and data wrap at its end.
//
// Order of one commit (crash at any point leaves either the old or the new state):
//   1. device flush        file data written so far is durable before the metadata that
//                          references it (macOS order: data -> journal -> home)
//   2. block lists at `end`, flush
//   3. journal header: end advanced, sequence_num = next, flush   <- the commit point
//   4. (caller) blocks home, flush
//   5. checkpoint(): header start = end (flushed by the next commit's step 1 or explicitly)
// A crash before 3 loses the transaction (the volume is as before it); after 3 the replay
// (ours or macOS's) completes it. Step 1 of the next commit makes 5 durable before new block
// lists are written, so lists of an unfinished transaction never sit behind a live `end`.
#include <cstdint>
#include <memory>
#include <vector>

#include "block_device.h"
#include "journal.h"
#include "status.h"

namespace hfs {

struct JournalBlock
{
    uint64_t target = 0;       // bytes from the volume start, multiple of unit()
    std::vector<uint8_t> data; // multiple of unit() bytes
};

struct JournalWriteStats
{
    uint64_t transactions = 0;
    uint64_t lists = 0;
    uint64_t blocks = 0;
    uint64_t bytes = 0;         // journal bytes written (headers + data)
    uint64_t wraps = 0;         // times the write position went past the buffer end
    bool     initialized = false; // the journal was kJINeedInit and was set up by open()
};

class JournalWriter
{
public:
    // The journal of a journaled volume. It must be empty (start == end) - a volume with a
    // pending journal has to be replayed first. A never initialized journal (kJINeedInit, as
    // mkfs.hfsplus leaves it) is initialized here like xnu journal_create() does: header
    // written, info block flag cleared, both flushed. External journals: Unsupported.
    static Status open(BlockDevice &dev, uint64_t volOffset, std::unique_ptr<JournalWriter> &out);
    // Persists the sequence number open() reserved for this mount (see open()). Call it once the
    // volume is known to be writable; open() itself does not touch the disk for an existing
    // journal. commit() persists it too, so skipping this is safe, only less strict.
    Status reserveSequence();

    uint32_t unit() const { return m_hdr.jhdrSize; }             // block granularity
    uint64_t journalOffset() const { return m_info.offset; }      // volume-relative
    uint64_t journalSize() const { return m_hdr.size; }
    uint32_t blhdrSize() const { return m_hdr.blhdrSize; }
    // Largest transaction (block list headers + data) that fits.
    uint64_t maxTransaction() const;
    // Journal bytes a transaction of these blocks takes.
    uint64_t transactionSize(const std::vector<JournalBlock> &blocks) const;
    // Upper bound of the same for `blocks` blocks of `bytes` bytes in all.
    uint64_t estimateSize(uint64_t bytes, uint64_t blocks) const;
    // Largest block commit() accepts.
    uint64_t maxBlock() const { return listDataLimit(); }
    const JournalHeader &header() const { return m_hdr; }
    const JournalWriteStats &stats() const { return m_stats; }
    bool     dirtyHeader() const { return m_hdrStale; }

    // Steps 1-3 above. On failure the journal header on disk is unchanged unless the error
    // came from step 3 itself (the caller treats the volume as failed either way).
    Status commit(const std::vector<JournalBlock> &blocks);
    // Step 5: start = end. flush: also flush the device (unmount).
    Status checkpoint(bool flush);

private:
    JournalWriter(BlockDevice &dev, uint64_t volOffset) : m_dev(dev), m_volOffset(volOffset) {}
    Status initialize(const VolumeHeader &vh);
    Status writeHeader();
    bool   jwrite(uint64_t pos, const uint8_t *p, size_t n); // circular
    uint64_t advance(uint64_t pos, uint64_t n) const;
    uint32_t listCapacity() const; // data blocks per list (block_info slots minus binfo[0])
    uint64_t listDataLimit() const;

    BlockDevice &m_dev;
    uint64_t     m_volOffset;
    uint64_t     m_volumeBytes = 0;
    JournalInfo  m_info;
    JournalHeader m_hdr;
    bool m_seqPending = false; // m_hdr.sequence was advanced in memory, not yet on disk
    std::vector<uint8_t> m_hdrBuf; // jhdr_size bytes as on disk (reserved bytes kept)
    bool         m_hdrStale = false; // start != end in memory, not yet written
    JournalWriteStats m_stats;
};

} // namespace hfs
