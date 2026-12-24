#pragma once
// Opening a "source" (stage 11): what pandata-hfsmount / the GUI point at, turned into the block
// device the HFS+ code reads. Layers, outermost first:
//   .sparsebundle directory            -> SparseBundleDevice
//   .sparseimage ("sprs")              -> SparseImageDevice
//   UDIF (.dmg with "koly")            -> UdifDevice (or the file itself if stored raw)
// Disks and partitions (\\.\...) have no layers. Only plain files, identity-raw UDIF images
// and disks can be opened writable; every other layer is read-only.
// Encrypted images and bundles are not supported: Err::Unsupported with a clear message.
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "block_device.h"
#include "disk_image.h"
#include "status.h"

namespace hfs {

struct SourceOptions
{
    bool writable = false;
};

struct OpenedSource
{
    std::unique_ptr<BlockDevice> dev;  // what the HFS+ code reads (offset 0 = start)
    std::vector<std::string> layers;   // "UDIF UDZO (zlib)", "sparse image (...)", ...
    std::vector<std::string> notes;
    bool readOnly = false;             // some layer cannot be written
    std::string readOnlyWhy;
};

// win32Error: for Err::Io from opening the file / device.
Status openSource(const std::wstring &path, const SourceOptions &opt, OpenedSource &out,
                  uint32_t *win32Error = nullptr);

// The same layers over a device in memory (fuzzing, tests): no sparse bundles, read-only.
Status openSourceDevice(std::unique_ptr<BlockDevice> dev, const SourceOptions &opt, OpenedSource &out);

// One line for the CLI / GUI: "UDIF UDZO (zlib)".
std::string describeLayers(const OpenedSource &s);

} // namespace hfs
