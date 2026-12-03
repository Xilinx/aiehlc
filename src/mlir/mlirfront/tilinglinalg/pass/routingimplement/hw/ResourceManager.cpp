/******************************************************************************
 * Copyright (C) 2025 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/

//====================================================================
// routingresource.cpp  —  ResourceMgr & RoutingTile implementation
//====================================================================
#include "hw/ResourceManager.h"
#include <cstdlib>
#include <iostream>
#include <cstdlib>
#include <algorithm> 
// ── global DataIO id init ──
std::atomic<int> DataIO::next_{0};

// ──────────────────────────────────────────────────────────────
// CoreMemAllocator impl
// ──────────────────────────────────────────────────────────────
CoreMemAllocator::CoreMemAllocator(uint32_t baseAddr, uint32_t totalSize)
    : baseAddr_(baseAddr), totalSize_(totalSize), nextFree_(baseAddr) {
    // Experimental: AIEHLC_DM_BUF_BASE=<addr> moves the start of the port-buffer area
    // (end stays at baseAddr+totalSize; the BCF stack shrinks to [0x70000, addr)).
    // Used to put A/B/C in different 16 KB DM banks (mm_i8_64_vec11 MEMORY_STALL study).
    const char *env = std::getenv("AIEHLC_DM_BUF_BASE");
    if (!env || !*env)
        return;
    char *end = nullptr;
    unsigned long v = std::strtoul(env, &end, 0);
    const uint32_t limit = baseAddr + totalSize;
    if (*end != '\0' || v < 0x71000 || v >= limit || (v % 0x1000) != 0) {
        std::cerr << "CoreMemAllocator: ignoring AIEHLC_DM_BUF_BASE=\"" << env
                  << "\" (need a 4 KB multiple in [0x71000, end))" << std::endl;
        return;
    }
    baseAddr_ = static_cast<uint32_t>(v);
    totalSize_ = limit - baseAddr_;
    nextFree_ = baseAddr_;
}

std::optional<uint32_t> CoreMemAllocator::allocate(const std::string &name, uint32_t size, uint32_t alignment,
                                                   int ownerId) {
    // If a buffer with the same name was already allocated, return the existing address.
    // All tiles share the same kernel ELF, so DMA BDs for different flows that reference
    // the same kernel buffer (e.g., buf_out_ping_0) must use the same address.
    for (const auto &slot : allocations_) {
        if (slot.symbolName == name)
            return slot.address;
    }
    if (const char *e = std::getenv("AIEHLC_CORE_BANKS"); e && *e && *e != '0') {
        if (auto addr = allocateBanked(name, size, alignment)) {
            allocations_.push_back({name, *addr, size, ownerId});
            return addr;
        }
    }
    // Align nextFree_ up to the requested alignment
    uint32_t aligned = (nextFree_ + alignment - 1) & ~(alignment - 1);
    // Keep the top kGlobalsReserve bytes for the linker's own .data/.bss (main()'s
    // sync_buffer, libme's control_rnd/_sat, kernel statics: the BCF reserves everything
    // outside this tile, so they must land here). A buffer that would eat into it goes
    // BELOW baseAddr_ instead, growing down; the stack ends at the lowest buffer
    // (getLowestAddr), so it gives up that space. Builds whose buffers fit are unchanged.
    constexpr uint32_t kGlobalsReserve = 0x400;
    if (aligned + size > baseAddr_ + totalSize_ - kGlobalsReserve) {
        uint32_t top = lowNext_ ? lowNext_ : baseAddr_;
        uint32_t down = (top - size) & ~(alignment - 1);
        if (down >= baseAddr_ - 0x6000) { // leave at least 0x2000 of stack above 0x70000
            lowNext_ = down;
            allocations_.push_back({name, down, size, ownerId});
            return down;
        }
    }
    if (aligned + size > baseAddr_ + totalSize_) {
        // Default layout keeps a 32 KB stack at [0x70000, 0x78000) although most kernels
        // need far less (GN+SiLU 512 B, vec8 192 B per kernel.calltree). Instead of failing,
        // take the space from the top of the stack: place the buffer just below the current
        // area start. The BCF stack becomes [0x70000, baseAddr_) and the kernel build checks
        // the chess "Maximum stack size" against it (script/hostcompile.sh). Not done when
        // AIEHLC_DM_BUF_BASE pins the layout, or below kStackBase + minStack.
        constexpr uint32_t kStackBase = 0x70000;
        uint32_t minStack = 0x1000;
        if (const char *ms = std::getenv("AIEHLC_DM_MIN_STACK"); ms && *ms)
            minStack = static_cast<uint32_t>(std::strtoul(ms, nullptr, 0));
        const char *pinned = std::getenv("AIEHLC_DM_BUF_BASE");
        uint32_t below = baseAddr_ >= size ? ((baseAddr_ - size) & ~(alignment - 1)) : 0;
        if ((!pinned || !*pinned) && below >= kStackBase + minStack) {
            std::cerr << "CoreMemAllocator: \"" << name << "\" (" << size << " B) placed at 0x" << std::hex
                      << below << " below the buffer area; core stack shrinks to 0x" << (below - kStackBase)
                      << std::dec << " B" << std::endl;
            allocations_.push_back({name, below, size, ownerId});
            totalSize_ += baseAddr_ - below;
            baseAddr_ = below;
            return below;
        }
        // A buffer larger than either side (e.g. a 43 KB resident block: 32 KB
        // area, 28 KB of stack above the minimum) can still straddle the area
        // start: take the highest free gap in [kStackBase + minStack, end) that
        // avoids every buffer, and move the area start (= stack top) down to it.
        if (!pinned || !*pinned) {
            // The top ~3 KB stay free: the klog ring sits at DM offset 0xF800
            // (kernel_log.h) and the linker needs room for the kernel's statics
            // (the same reserve as convautotile's portBufferLimit).
            const uint32_t end = baseAddr_ + totalSize_ - 3072, floor = kStackBase + minStack;
            std::vector<uint32_t> tops = {end};
            for (const auto &slot : allocations_)
                tops.push_back(slot.address);
            std::sort(tops.rbegin(), tops.rend());
            for (uint32_t top : tops) {
                if (top < floor + size)
                    continue;
                const uint32_t x = (top - size) & ~(alignment - 1);
                if (x < floor || overlaps(x, size))
                    continue;
                std::cerr << "CoreMemAllocator: \"" << name << "\" (" << size << " B) placed at 0x" << std::hex << x
                          << " across the buffer-area start; core stack shrinks to 0x"
                          << (std::min(baseAddr_, x) - kStackBase) << std::dec << " B" << std::endl;
                allocations_.push_back({name, x, size, ownerId});
                if (x < baseAddr_) {
                    totalSize_ += baseAddr_ - x;
                    baseAddr_ = x;
                }
                return x;
            }
        }
        std::cerr << "CoreMemAllocator: out of memory for \"" << name << "\" (need " << size << " bytes, "
                  << (baseAddr_ + totalSize_ - aligned) << " available above, "
                  << (baseAddr_ > kStackBase + minStack ? baseAddr_ - kStackBase - minStack : 0)
                  << " below down to a " << minStack << " B stack)" << std::endl;
        return std::nullopt;
    }
    allocations_.push_back({name, aligned, size, ownerId});
    nextFree_ = aligned + size;
    return aligned;
}

const std::vector<CoreMemSlot> &CoreMemAllocator::getAllocations() const { return allocations_; }

uint32_t CoreMemAllocator::getAddress(const std::string &name) const {
    for (const auto &slot : allocations_) {
        if (slot.symbolName == name)
            return slot.address;
    }
    return 0;
}

uint32_t CoreMemAllocator::getSize(const std::string &name) const {
    for (const auto &slot : allocations_) {
        if (slot.symbolName == name)
            return slot.size;
    }
    return 0;
}

// AIEHLC_CORE_BANKS=1: the core reads both input windows every MAC cycle, and AIE-ML data
// memory is four 16 KB banks (0x70000, 0x74000, 0x78000, 0x7C000).  Sequential placement
// puts all four input windows in bank 2, so the A and B loads collide; mlir-aie's
// bank-aware allocator gives each buffer its own bank.  Here input k (ping and pong)
// takes bank 2 + k, and outputs grow down from 0x78000 into the top of the stack banks
// (the stack then ends below them, see getLowestAddr).  Returns nullopt for anything else,
// which falls back to sequential placement.
std::optional<uint32_t> CoreMemAllocator::allocateBanked(const std::string &name, uint32_t size, uint32_t alignment) {
    constexpr uint32_t kBank = 0x4000;
    auto suffix = [&](const std::string &prefix) -> int {
        if (name.compare(0, prefix.size(), prefix) != 0)
            return -1;
        return std::atoi(name.c_str() + prefix.size());
    };
    int k = std::max(suffix("buf_in_ping_"), suffix("buf_in_pong_"));
    if (k == 0 || k == 1) {
        uint32_t bankBase = baseAddr_ + k * kBank;
        uint32_t &cur = bankNext_[k];
        if (cur == 0)
            cur = bankBase;
        uint32_t aligned = (cur + alignment - 1) & ~(alignment - 1);
        if (aligned + size > bankBase + kBank)
            return std::nullopt;
        cur = aligned + size;
        return aligned;
    }
    if (name.compare(0, 8, "buf_out_") == 0) {
        if (outNext_ == 0)
            outNext_ = baseAddr_;
        uint32_t addr = (outNext_ - size) & ~(alignment - 1);
        outNext_ = addr;
        return addr;
    }
    return std::nullopt;
}

uint32_t CoreMemAllocator::getLowestAddr() const {
    uint32_t lo = baseAddr_;
    for (const auto &slot : allocations_)
        lo = std::min(lo, slot.address);
    return lo;
}

void CoreMemAllocator::reset() {
    nextFree_ = baseAddr_;
    bankNext_[0] = bankNext_[1] = 0;
    outNext_ = 0;
    lowNext_ = 0;
    allocations_.clear();
}

DataIO::DataIO(IOType tp, int r, int c, DMADIRECTION dir, int channel, std::string nm, std::string cmt)
    : id_(++next_), rowpos_(r), colpos_(c), type_(tp), dmaDirection_(dir), channel_(channel), name_(std::move(nm)), comment_(std::move(cmt)) {}
// ──────────────────────────────────────────────────────────────
// RoutingTile impl
// ──────────────────────────────────────────────────────────────
RoutingTile::RoutingTile(int r, int c, TileType tt, const std::vector<PortTemplate> &Portinfo, int numBds, int numLocks)
    : row_(r), col_(c), type_(tt), bdPool_(numBds), lockPool_(numLocks) {
    for(const auto& tp : Portinfo){
        auto& vec = (tp.role==PortRole::Master)?
                     banks_[tp.dir].master : banks_[tp.dir].slave;
        vec.resize(tp.ports);
        for (int i = 0; i < std::min(tp.ports, (int)tp.available_ports.size()); i++) {
            vec[i].setportNum(tp.available_ports[i]);
        }
    }
}

// ── BD resource management ──
std::optional<int> RoutingTile::allocateBd(int ownerId) {
    for (int i = 0; i < (int)bdPool_.size(); ++i) {
        if (!bdPool_[i].used) {
            bdPool_[i].used = true;
            bdPool_[i].ownerId = ownerId;
            return i;
        }
    }
    return std::nullopt;
}

bool RoutingTile::releaseBd(int bdId, int ownerId) {
    if (bdId < 0 || bdId >= (int)bdPool_.size())
        return false;
    auto &slot = bdPool_[bdId];
    if (!slot.used)
        return false;
    if (ownerId >= 0 && slot.ownerId != ownerId)
        return false;
    slot.used = false;
    slot.ownerId = -1;
    return true;
}

bool RoutingTile::reserveBd(int bdId, int ownerId) {
    if (bdId < 0 || bdId >= (int)bdPool_.size())
        return false;
    auto &slot = bdPool_[bdId];
    if (slot.used && slot.ownerId != ownerId)
        return false;
    slot.used = true;
    slot.ownerId = ownerId;
    return true;
}

bool RoutingTile::isBdFree(int bdId) const {
    if (bdId < 0 || bdId >= (int)bdPool_.size())
        return false;
    return !bdPool_[bdId].used;
}

int RoutingTile::freeBdCount() const {
    int n = 0;
    for (auto &s : bdPool_)
        if (!s.used)
            ++n;
    return n;
}

// ── Lock resource management ──
std::optional<int> RoutingTile::allocateLock(int ownerId) {
    for (int i = 0; i < (int)lockPool_.size(); ++i) {
        if (!lockPool_[i].used) {
            lockPool_[i].used = true;
            lockPool_[i].ownerId = ownerId;
            return i;
        }
    }
    return std::nullopt;
}

std::optional<int> RoutingTile::allocateLockPair(int ownerId, int &lockA, int &lockB) {
    int first = -1;
    for (int i = 0; i < (int)lockPool_.size(); ++i) {
        if (!lockPool_[i].used) {
            if (first < 0) {
                first = i;
            } else {
                lockPool_[first].used = true;
                lockPool_[first].ownerId = ownerId;
                lockPool_[i].used = true;
                lockPool_[i].ownerId = ownerId;
                lockA = first;
                lockB = i;
                return first;
            }
        }
    }
    return std::nullopt;
}

bool RoutingTile::releaseLock(int lockId, int ownerId) {
    if (lockId < 0 || lockId >= (int)lockPool_.size())
        return false;
    auto &slot = lockPool_[lockId];
    if (!slot.used)
        return false;
    if (ownerId >= 0 && slot.ownerId != ownerId)
        return false;
    slot.used = false;
    slot.ownerId = -1;
    return true;
}

bool RoutingTile::isLockFree(int lockId) const {
    if (lockId < 0 || lockId >= (int)lockPool_.size())
        return false;
    return !lockPool_[lockId].used;
}

int RoutingTile::freeLockCount() const {
    int n = 0;
    for (auto &s : lockPool_)
        if (!s.used)
            ++n;
    return n;
}

uint32_t RoutingTile::getPortnumFromPortIdx(PortDirection dir, PortRole role, uint32_t portidx)
{
     auto& vec = (role==PortRole::Master)? banks_[dir].master : banks_[dir].slave;
     //if vec is empty or the portNum is default -1, then port idx is the portnum
     if (vec.empty() || (-1 == vec[portidx].getportNum())) {
        return portidx;
     }
     return vec[portidx].getportNum();
}

std::optional<int> RoutingTile::occupyport(IOType io, PortDirection dir, int ioId){
    //the steam switch on the tile have master and slave port, when it output data
    // the slave port is used and connect to neighbor tile master, when input the
    //master port is the interface
    auto& vec = (io==IOType::Input)? banks_[dir].master : banks_[dir].slave;
    for (int i = 0; i < (int)vec.size(); i++) {
        auto portidx = allocate(io, i, dir, ioId);
        if (portidx) {
            return portidx;
        }
    }
    return std::nullopt;
}
std::optional<int> RoutingTile::allocate(IOType io, int portidx, PortDirection dir, int ioId){
    //the steam switch on the tile have master and slave port, when it output data
    // the slave port is used and connect to neighbor tile master, when input the
    //master port is the interface
    auto& vec = (io==IOType::Input)? banks_[dir].master : banks_[dir].slave;
    //for(int ch=0; ch<(int)vec.size(); ++ch){
    if(!vec[portidx].used){ 
        vec[portidx].used=true;
        vec[portidx].invalid=false;
        vec[portidx].ioId = ioId;
        //keep portNum no change as the allocate only mark the port as used and should not change portnum
        return portidx; 
    }
    //}
    return std::nullopt;
}

bool RoutingTile::releaseByIo(IOType io, int portidx,  PortDirection dir, int ioId){
    auto& vec = (io==IOType::Input)? banks_[dir].slave : banks_[dir].master;
    //for(auto& slot: vec) 
    auto& slot = vec[portidx];
    if(slot.used && slot.ioId==ioId) {
        slot = {};
        return true;
    }
    return false;
}

bool RoutingTile::reservePortNumber(PortDirection dir, PortRole role, int portNum, int ownerId) {
    auto bankIt = banks_.find(dir);
    if (bankIt == banks_.end())
        return true;
    auto &ports = role == PortRole::Master ? bankIt->second.master : bankIt->second.slave;
    for (int i = 0; i < static_cast<int>(ports.size()); ++i) {
        auto &port = ports[i];
        int hardwarePort = port.getportNum() < 0 ? i : port.getportNum();
        if (hardwarePort != portNum)
            continue;
        if (port.used && port.ioId != ownerId)
            return false;
        port.used = true;
        port.invalid = false;
        port.ioId = ownerId;
        return true;
    }
    return true;
}

// ──────────────────────────────────────────────────────────────
// ResourceMgr impl
// ──────────────────────────────────────────────────────────────
std::once_flag              ResourceMgr::flag_;
std::shared_ptr<ResourceMgr> ResourceMgr::singleton_;

ResourceMgr::ResourceMgr(std::unique_ptr<IHwResource> resource, TileType defType){
    int rows = resource->getRows();
    int cols = resource->getColumns();
    tiles_.resize(rows);
    for(int r=0;r<rows;++r){
        tiles_[r].reserve(cols);
        for(int c=0;c<cols;++c){
            TileType tt = resource->tileType(r, c);
            auto& portsinfo = resource->getPortsForTileType(tt);
            auto dmaLim = resource->getDmaLimits(tt);
            tiles_[r].emplace_back(r, c, tt, portsinfo, dmaLim.numBds, dmaLim.numLocks);
        }
    }
    resource_ = std::move(resource);
    lastdioid = 0;
    InitSHIMNocList();
}

void ResourceMgr::setPartitionBounds(int startCol, int endCol, int startRow, int endRow) {
    partitionStartCol_ = startCol;
    partitionEndCol_ = endCol;
    partitionStartRow_ = startRow;
    partitionEndRow_ = endRow;
    std::cout << "[ResourceMgr] Partition bounds set: col=[" << startCol << "," << endCol << "] row=[" << startRow
              << "," << endRow << "]" << std::endl;
}

void ResourceMgr::InitSHIMNocList() {
    auto& shimnocs = resource_->getShimNoc();
    for (auto x:shimnocs) {
        addShimTile(std::make_shared<ShimTile>(0, x, 2, 2));
    }
}

void ResourceMgr::addShimTile(std::shared_ptr<ShimTile> shim) {
       TileCoord key{shim->row(), shim->col()};
       shimTiles_[key] = std::move(shim);
}

uint32_t ResourceMgr::allocdioid() {
    return ++lastdioid;
}

RoutingTile& ResourceMgr::tile(int r,int c){ return tiles_[r][c]; }
const RoutingTile& ResourceMgr::tile(int r,int c) const { return tiles_[r][c]; }

std::shared_ptr<DataIO> ResourceMgr::createDataIO(IOType tp, int r, int c, DMADIRECTION dir, int channel, std::string nm, std::string cmt) {
    std::shared_ptr<DataIO> dataioptr = std::make_shared<DataIO>(tp, r, c, dir, channel, nm, cmt);
    DataIOMap[dataioptr->id()] = dataioptr;
    TileType tt =resource_->tileType(r, c);
    if (tt == TileType::Shim) {
        RoutingTile& t = tile(r, c);
        auto portidx = t.occupyport(tp,PortDirection::South, dataioptr->id());
        if (portidx) {
            // Must match the bank selection in occupyport: Input uses Master, Output uses Slave
            uint32_t portnum = t.getPortnumFromPortIdx(
                PortDirection::South, (tp == IOType::Input) ? PortRole::Master : PortRole::Slave, *portidx);
            auto shimport = std::make_optional<ShimIOPort>(tp,PortDirection::South,  portnum);
            dataioptr->setshimport(shimport);
        }
        
        // Register the shim column, channel, and direction to ioId mapping
        registerShimChannelMapping(c, channel, dir, dataioptr->id());
    }
    return dataioptr;
}
// ---------- linkAvailable ----------
bool ResourceMgr::linkAvailable(Point a, Point b, int& portIdx) const {
    PortDirection dir=getDir(a,b), odir=opposite(dir);
    const auto &va_slave = tile(a.r, a.c).bank(dir).slave;
    const auto &vb_master = tile(b.r, b.c).bank(odir).master;
    const auto &va_master = tile(a.r, a.c).bank(dir).master;
    const auto &vb_slave = tile(b.r, b.c).bank(odir).slave;
    int lim = std::min<int>(va_slave.size(), vb_master.size());
    for (int ch = 0; ch < lim; ++ch) {
        if (va_slave[ch].used || vb_master[ch].used)
            continue;
        bool a_reverse_used = (ch < (int)va_master.size()) && va_master[ch].used;
        bool b_reverse_used = (ch < (int)vb_slave.size()) && vb_slave[ch].used;
        if (a_reverse_used || b_reverse_used)
            continue;
        portIdx = ch;
        return true;
    }
    return false;
}

bool ResourceMgr::portDirAvailable(Point a, int& portIdx, PortDirection direction, bool master) const {
    const auto &va = master ? tile(a.r, a.c).bank(direction).master : tile(a.r, a.c).bank(direction).slave;
    int lim = va.size();
    for(int ch=0; ch<lim; ++ch)
        if(!va[ch].used ){ portIdx=ch; return true; }
    return false;
}

// ---------- occupyLink ----------
bool ResourceMgr::occupyLink(Point a, Point b,const int ioId,int& portidx, PortDirection& directionAtoB, PortDirection& directionBtoA) {
    int chosenPort; if(!linkAvailable(a,b,portidx)) return false;
    directionAtoB=getDir(a,b);
    directionBtoA=opposite(directionAtoB);
    if (tile(a.r,a.c).allocate(IOType::Output, portidx, directionAtoB , ioId) &&
        tile(b.r,b.c).allocate(IOType::Input, portidx, directionBtoA, ioId) ) {
            return true;
    }
    return false;
}

bool ResourceMgr::occupyLinkAtPort(Point a, Point b, const int ioId, int portidx, PortDirection& directionAtoB,
                                   PortDirection& directionBtoA) {
    directionAtoB = getDir(a, b);
    directionBtoA = opposite(directionAtoB);
    const auto &va_out = tile(a.r, a.c).bank(directionAtoB).slave;
    const auto &vb_in = tile(b.r, b.c).bank(directionBtoA).master;
    if (portidx < 0 || portidx >= (int)va_out.size() || portidx >= (int)vb_in.size())
        return false;
    if (va_out[portidx].used || vb_in[portidx].used)
        return false;
    return tile(a.r, a.c).allocate(IOType::Output, portidx, directionAtoB, ioId) &&
           tile(b.r, b.c).allocate(IOType::Input, portidx, directionBtoA, ioId);
}

bool ResourceMgr::occupyPointDirection(Point a,int& portidx, PortDirection& pd, bool slave) {
    if (!portDirAvailable(a, portidx, pd, !slave))
        return false;
    if(tile(a.r,a.c).allocate(IOType::Output, portidx, pd , 0)) {
        return true;
    }
    return false;
}

// ---------- releaseLink (by ioId) ----------
bool ResourceMgr::releaseLink(Point a, Point b, int ioId,int portidx){
    PortDirection dir=getDir(a,b), odir=opposite(dir);
    bool ret = tile(a.r,a.c).releaseByIo(IOType::Output,portidx, dir , ioId);
    ret |= tile(b.r,b.c).releaseByIo(IOType::Input ,portidx, odir, ioId);
    return ret;
}

int ResourceMgr::rows() const {
    return resource_->getRows();
}
int ResourceMgr::cols() const {
    return resource_->getColumns();
}
//-------------------------
std::optional<FoundDmaSlot> ResourceMgr::freeShimNoc(std::optional<TypeBasedTileLoc> ioPaireddstTileloc,
                                                     DMADIRECTION direct,
                                                     int requesterIoId) const {
    auto iopaireddst = ioPaireddstTileloc->loc;
    std::shared_ptr<ShimTile> findShimTile;
    // AIEHLC_SHIM_BALANCE=1: prefer the shim tile with the fewest channels of this
    // direction already allocated, then the nearest. Default (nearest only) puts
    // every mesh row's gather on the columns next to its LAST core, so a 4x4 GEMM
    // loads two shim tiles with all four outputs while two others idle.
    const char *bal = std::getenv("AIEHLC_SHIM_BALANCE");
    const bool balance = bal && *bal && *bal != '0';
    for (const auto& kv : shimTiles_) {
        ShimTile& t = *(kv.second);
        // Skip shim tiles outside partition column bounds
        if (hasPartition() && !isColInPartition(t.col()))
            continue;
        if (requesterIoId >= 0 && t.isReserved() && t.getReservedByIoId() != requesterIoId)
            continue;
        if ( t.hasAnyFreeChannelForEngine(direct)) {
            if (!findShimTile) {
                findShimTile = kv.second;
                continue;
            }
            auto c = t.col();
            uint32_t new_distance = std::abs((int)c - (int)iopaireddst.c);
            uint32_t old_distance = std::abs((int)findShimTile->col() - (int)iopaireddst.c);
            if (balance) {
                const int nu = t.allocatedCount(direct), ou = findShimTile->allocatedCount(direct);
                if (nu < ou || (nu == ou && new_distance < old_distance))
                    findShimTile = kv.second;
                continue;
            }
            if (new_distance < old_distance) {
                findShimTile = kv.second;
                continue;
            }
        }
    }

    if (findShimTile) {
        std::optional<int> ch = findShimTile->allocate(direct, -1 , requesterIoId);
        if (ch) {
           return std::make_optional <FoundDmaSlot> (FoundDmaSlot{direct, Point{0, findShimTile->col()}, static_cast <int> (*ch)});
        }
    }
    return  std::nullopt;
}
// ---------- freeShim example ----------
std::optional<Point> ResourceMgr::freeShimNoc(std::optional<Point> dst) const {
    auto& shimnocs = resource_->getShimNoc();
    auto max_distance = resource_->getColumns();
    bool findAvailable = false;
    Point shimNoc = {0,-1};
    for(auto c:shimnocs){
        // Skip shim tiles outside partition column bounds
        if (hasPartition() && !isColInPartition(c))
            continue;
        const RoutingTile& t = tile(0, c);
        if(t.type()!=TileType::Shim) continue;
        const auto& north = t.bank(PortDirection::North).slave;
        for (auto x:north) {
            if (!x.used) {
                //find the most distance close shim noc to the dst in col
                findAvailable = true;
                if (!dst) {
                    return Point{ 0, (int)c};
                } else {
                    uint32_t new_distance = std::abs((int)c - (int)dst->c);
                    uint32_t old_distance = std::abs((int)shimNoc.c - (int)dst->c);
                    if (shimNoc.c <0 || (new_distance < old_distance)) {
                        shimNoc = Point{ 0, (int)c};
                    }
                }
                
            }
        }
    }
    if (findAvailable) {
        return shimNoc;
    }
    return std::nullopt;
}

std::optional<Point> ResourceMgr::freeShimNoc(std::optional<TypeBasedTileLoc> loc) const {
    int row_offset = 0;
    if (!loc) {
        return std::nullopt;
    }
    
    Point abspos = loc->loc;
    switch(loc->ttype) {
        case TileType::Core:
            abspos.r = resource_->absTileRow(TileType::Core, loc->loc.r);
            break;
        case TileType::Mem:
            abspos.r = resource_->absTileRow(TileType::Mem, loc->loc.r);
            break;
        case TileType::Shim:
        case TileType::NocShim:
        case TileType::PLShim:
        case TileType::PLNocShim:
            abspos.r = resource_->absTileRow(TileType::Shim, loc->loc.r);
             break;
        case TileType::Unknown:
            std::cout << "the tile type is unknow check failed, force return" << std::endl;
            return std::nullopt;
    }
    std::cout << " relative row is " << loc->loc.r << " abs row is " << abspos.r << std::endl;
    auto absdstpoint = std::make_optional(abspos);
    return freeShimNoc(absdstpoint);
}

bool ResourceMgr::init(std::unique_ptr<IHwResource> resource, TileType defType)
{
  
    bool created = false;
    std::call_once(ResourceMgr::flag_, [&]{
        singleton_ = std::make_shared<ResourceMgr>(std::move(resource), defType);
        created = true;
    });
    return created; // true = created by this call, false = already created earlier
}

std::shared_ptr<ResourceMgr> ResourceMgr::instance()
{
    if (!singleton_)
        throw std::runtime_error("ResourceMgr::init() has not been called");
    return singleton_;
}

// Check if a specific tile is reserved
bool ResourceMgr::isTileReserved(int r, int c) const {
    if (r < 0 || r >= rows() || c < 0 || c >= cols()) {
        return true; // Out of bounds tiles are considered reserved
    }
    return tile(r, c).isReserved();
}

// Reserve a specific tile for a DataIO
bool ResourceMgr::reserveTile(int r, int c, int ioId) {
    if (r < 0 || r >= rows() || c < 0 || c >= cols()) {
        return false; // Out of bounds
    }
    
    // Check if the tile is already reserved
    if (tile(r, c).isReserved()) {
        return false;
    }
    
    // Reserve the tile
    tile(r, c).setReserved(true, ioId);
    
    // Add this tile to the DataIO's reserved tiles list
    auto it = DataIOMap.find(ioId);
    if (it != DataIOMap.end()) {
        it->second->addReservedTile({r, c});
    }
    
    return true;
}

// Release all tiles reserved for a specific DataIO
void ResourceMgr::releaseReservedTiles(int ioId) {
    // Find all tiles reserved by this DataIO
    for (int r = 0; r < rows(); r++) {
        for (int c = 0; c < cols(); c++) {
            if (tile(r, c).isReserved() && tile(r, c).getReservedByIoId() == ioId) {
                tile(r, c).setReserved(false, -1);
            }
        }
    }
    
    // Clear the DataIO's reserved tiles list
    auto it = DataIOMap.find(ioId);
    if (it != DataIOMap.end()) {
        it->second->clearReservedTiles();
    }
}

// Get all tiles reserved by a specific DataIO
std::vector<Point> ResourceMgr::getReservedTilesForDataIo(int ioId) const {
    auto it = DataIOMap.find(ioId);
    if (it != DataIOMap.end()) {
        return it->second->getReservedTiles();
    }
    return {};
}

// Reserve multiple tiles for a DataIO using a strategy
// Reserve multiple tiles for a DataIO using a strategy with proximity consideration
// Original reserveTiles with startPoint, enhanced with type support
bool ResourceMgr::reserveTiles(int ioId, int numTiles, ReservationStrategy strategy, 
                              std::vector<Point>& allocatedTiles,
                              std::optional<TileType> requestedType,
                              std::optional<Point> startPoint) {
    allocatedTiles.clear();
    
    if (numTiles <= 0) {
        return true; // No tiles to allocate
    }
    
    // Get the DataIO's location
    auto it = DataIOMap.find(ioId);
    if (it == DataIOMap.end()) {
        return false; // Invalid DataIO ID
    }
    
    int dataIoRow = it->second->rowpos();
    int dataIoCol = it->second->colpos();
    
    // Override with startPoint if provided
    if (startPoint.has_value()) {
        dataIoRow = startPoint.value().r;
        dataIoCol = startPoint.value().c;
    }
    
    if (strategy == ReservationStrategy::COLUMN_FIRST) {
        // Create a vector of columns sorted by proximity to the DataIO column
        // Only include columns within partition bounds
        std::vector<int> colsByProximity;
        for (int c = 0; c < cols(); c++) {
            if (isTileInPartition(0, c))
                colsByProximity.push_back(c);
        }

        // Sort columns by distance to DataIO column
        std::sort(colsByProximity.begin(), colsByProximity.end(),
                  [dataIoCol](int a, int b) { return std::abs(a - dataIoCol) < std::abs(b - dataIoCol); });

        // Try each column in order of proximity to DataIO
        for (int c : colsByProximity) {
            int consecutiveAvailable = 0;
            int firstAvailableRow = -1;

            // Look for consecutive available tiles in this column (within partition row bounds)
            for (int r = 0; r < rows(); r++) {
                // Skip rows outside partition bounds
                if (!isRowInPartition(r))
                    continue;
                // Check if tile is available and matches requested type if specified
                bool tileAvailable = !isTileReserved(r, c);
                if (requestedType.has_value()) {
                    tileAvailable = tileAvailable && (tile(r, c).type() == requestedType.value());
                }
                
                if (tileAvailable) {
                    if (consecutiveAvailable == 0) {
                        firstAvailableRow = r;
                    }
                    consecutiveAvailable++;
                    
                    // If we found enough tiles, reserve them
                    if (consecutiveAvailable == numTiles) {
                        // Temporarily store allocated tiles
                        std::vector<Point> tempAllocated;
                        
                        // Try to reserve all needed tiles
                        bool allReserved = true;
                        for (int i = 0; i < numTiles; i++) {
                            int row = firstAvailableRow + i;
                            Point p{row, c};
                            if (reserveTile(row, c, ioId)) {
                                tempAllocated.push_back(p);
                            } else {
                                allReserved = false;
                                break;
                            }
                        }
                        
                        if (allReserved) {
                            allocatedTiles = tempAllocated;
                            return true;
                        } else {
                            // Rollback partial allocations
                            for (const auto& p : tempAllocated) {
                                tile(p.r, p.c).setReserved(false, -1);
                            }
                            // Try next column
                            break;
                        }
                    }
                } else {
                    // Reset consecutive count when we hit a reserved/wrong type tile
                    consecutiveAvailable = 0;
                }
            }
        }
    } else { // ROW_FIRST strategy
        // Create a vector of rows sorted by proximity to the DataIO row
        // Only include rows within partition bounds
        std::vector<int> rowsByProximity;
        for (int r = 0; r < rows(); r++) {
            if (isRowInPartition(r))
                rowsByProximity.push_back(r);
        }

        // Sort rows by distance to DataIO row
        std::sort(rowsByProximity.begin(), rowsByProximity.end(),
                  [dataIoRow](int a, int b) { return std::abs(a - dataIoRow) < std::abs(b - dataIoRow); });

        // Try each row in order of proximity to DataIO
        for (int r : rowsByProximity) {
            int consecutiveAvailable = 0;
            int firstAvailableCol = -1;

            // Look for consecutive available tiles in this row (within partition col bounds)
            for (int c = 0; c < cols(); c++) {
                // Skip columns outside partition bounds
                if (!isColInPartition(c))
                    continue;
                // Check if tile is available and matches requested type if specified
                bool tileAvailable = !isTileReserved(r, c);
                if (requestedType.has_value()) {
                    tileAvailable = tileAvailable && (tile(r, c).type() == requestedType.value());
                }
                
                if (tileAvailable) {
                    if (consecutiveAvailable == 0) {
                        firstAvailableCol = c;
                    }
                    consecutiveAvailable++;
                    
                    // If we found enough tiles, reserve them
                    if (consecutiveAvailable == numTiles) {
                        // Temporarily store allocated tiles
                        std::vector<Point> tempAllocated;
                        
                        // Try to reserve all needed tiles
                        bool allReserved = true;
                        for (int i = 0; i < numTiles; i++) {
                            int col = firstAvailableCol + i;
                            Point p{r, col};
                            if (reserveTile(r, col, ioId)) {
                                tempAllocated.push_back(p);
                            } else {
                                allReserved = false;
                                break;
                            }
                        }
                        
                        if (allReserved) {
                            allocatedTiles = tempAllocated;
                            return true;
                        } else {
                            // Rollback partial allocations
                            for (const auto& p : tempAllocated) {
                                tile(p.r, p.c).setReserved(false, -1);
                            }
                            // Try next row
                            break;
                        }
                    }
                } else {
                    // Reset consecutive count when we hit a reserved/wrong type tile
                    consecutiveAvailable = 0;
                }
            }
        }
    }
    
    // If we get here, allocation failed
    return false;
}

// Register shim column, channel, and direction to ioId mapping
void ResourceMgr::registerShimChannelMapping(int shimCol, int channel, DMADIRECTION direction, int ioId) {
    shimChannelToIoIdMap_[std::make_tuple(shimCol, channel, direction)] = ioId;
}

// Find ioId based on shim column, channel number, and direction
std::optional<int> ResourceMgr::findIoIdByShimChannel(int shimCol, int channel, DMADIRECTION direction) const {
    auto key = std::make_tuple(shimCol, channel, direction);
    auto it = shimChannelToIoIdMap_.find(key);
    if (it != shimChannelToIoIdMap_.end()) {
        return it->second;
    }
    return std::nullopt;
}

// Find DataIO object by shim column, channel, and direction
std::shared_ptr<DataIO> ResourceMgr::findDataIOByShimChannel(int shimCol, int channel, DMADIRECTION direction) const {
    auto ioIdOpt = findIoIdByShimChannel(shimCol, channel, direction);
    if (ioIdOpt) {
        int ioId = *ioIdOpt;
        auto dioIt = DataIOMap.find(ioId);
        if (dioIt != DataIOMap.end()) {
            return dioIt->second;
        }
    }
    return nullptr;
}

// ──────────────────────────────────────────────────────────────
// Tile-level BD resource management
// ──────────────────────────────────────────────────────────────
std::optional<int> ResourceMgr::allocateTileBd(int row, int col, int ownerId) {
    if (row < 0 || row >= rows() || col < 0 || col >= cols())
        return std::nullopt;
    return tile(row, col).allocateBd(ownerId);
}

// ──────────────────────────────────────────────────────────────
// KERNELCONFIGOFFLOAD per-tile plan (host path -> kernel path)
// ──────────────────────────────────────────────────────────────
void ResourceMgr::addCoreOffloadTile(const CoreOffloadTileConfig &cfg) {
    // Upsert on (col, row, direction, FLOW). The flow must be part of the key: a
    // core tile legitimately participates in more than one flow on the SAME
    // direction — e.g. a column-grouped input flow and a row-grouped input flow
    // both feed the same tile's S2MM. Keying on (col,row,direction) alone made
    // the later flow overwrite the earlier one, which silently emptied the
    // earlier flow's membership in the debug provenance map (its shim MM2S badge
    // then highlighted no destination tiles).
    //
    // Re-visiting the same (tile, direction, flow) still refreshes in place, so a
    // re-walk cannot duplicate an arm of the kernel-side dispatch.
    for (auto &e : coreOffloadPlan_) {
        if (e.col == cfg.col && e.row == cfg.row && e.isOutput == cfg.isOutput && e.flowIndex == cfg.flowIndex) {
            e = cfg;
            return;
        }
    }
    coreOffloadPlan_.push_back(cfg);
}

bool ResourceMgr::releaseTileBd(int row, int col, int bdId, int ownerId) {
    if (row < 0 || row >= rows() || col < 0 || col >= cols())
        return false;
    return tile(row, col).releaseBd(bdId, ownerId);
}

int ResourceMgr::freeTileBdCount(int row, int col) const {
    if (row < 0 || row >= rows() || col < 0 || col >= cols())
        return 0;
    return tile(row, col).freeBdCount();
}

// ──────────────────────────────────────────────────────────────
// Tile-level Lock resource management
// ──────────────────────────────────────────────────────────────
std::optional<int> ResourceMgr::allocateTileLock(int row, int col, int ownerId) {
    if (row < 0 || row >= rows() || col < 0 || col >= cols())
        return std::nullopt;
    return tile(row, col).allocateLock(ownerId);
}

std::optional<int> ResourceMgr::allocateTileLockPair(int row, int col, int ownerId, int &lockA, int &lockB) {
    if (row < 0 || row >= rows() || col < 0 || col >= cols())
        return std::nullopt;
    return tile(row, col).allocateLockPair(ownerId, lockA, lockB);
}

bool ResourceMgr::releaseTileLock(int row, int col, int lockId, int ownerId) {
    if (row < 0 || row >= rows() || col < 0 || col >= cols())
        return false;
    return tile(row, col).releaseLock(lockId, ownerId);
}

int ResourceMgr::freeTileLockCount(int row, int col) const {
    if (row < 0 || row >= rows() || col < 0 || col >= cols())
        return 0;
    return tile(row, col).freeLockCount();
}

// ──────────────────────────────────────────────────────────────
// Global pkt_id pool management
// ──────────────────────────────────────────────────────────────
std::optional<int> ResourceMgr::allocatePktId(int ownerId) {
    for (int i = 1; i < kMaxPktId; ++i) { // Start at 1; pkt_id=0 reserved
        if (!pktIdPool_[i].used) {
            pktIdPool_[i].used = true;
            pktIdPool_[i].ownerId = ownerId;
            return i;
        }
    }
    return std::nullopt; // all 31 slots (1-31) exhausted
}

std::optional<int> ResourceMgr::allocatePktIdRun(int n, int ownerId) {
    for (int base = 1; n > 0 && base + n <= kMaxPktId; ++base) {
        bool free = true;
        for (int i = 0; i < n && free; ++i)
            free = !pktIdPool_[base + i].used;
        if (!free)
            continue;
        for (int i = 0; i < n; ++i) {
            pktIdPool_[base + i].used = true;
            pktIdPool_[base + i].ownerId = ownerId;
        }
        return base;
    }
    return std::nullopt;
}

bool ResourceMgr::releasePktId(int pktId, int ownerId) {
    if (pktId < 0 || pktId >= kMaxPktId)
        return false;
    auto &slot = pktIdPool_[pktId];
    if (!slot.used)
        return false;
    if (ownerId >= 0 && slot.ownerId != ownerId)
        return false;
    slot.used = false;
    slot.ownerId = -1;
    return true;
}

std::optional<int> ResourceMgr::flowPktId(int indexInFlow) const {
    for (int i = 1, n = 0; i < kMaxPktId; ++i) { // pkt_id=0 reserved
        if (pktIdPool_[i].used && pktIdPool_[i].ownerId == kControlPlaneOwner)
            continue;
        if (n++ == indexInFlow)
            return i;
    }
    return std::nullopt;
}

bool ResourceMgr::isPktIdFree(int pktId) const {
    if (pktId < 0 || pktId >= kMaxPktId)
        return false;
    return !pktIdPool_[pktId].used;
}

// ──────────────────────────────────────────────────────────────
// Control-plane resource reservation (excludes control-plane stream-switch
// resources from routing/scheduling). Reads the reservation table
// (aie_runtime_resource.c)
// ──────────────────────────────────────────────────────────────
void ResourceMgr::reserveControlPlaneResources(rt_res_gen gen) {
    if (controlPlaneReserved_)
        return; // idempotent

    // 1. Exclude reserved pkt-ids so allocatePktId never hands them out.
    uint32_t pmask = __Runtime_res_reserved_pktid_mask(gen);
    for (int i = 0; i < kMaxPktId; ++i) {
        if (pmask & (1u << i)) {
            if (pktIdPool_[i].used && pktIdPool_[i].ownerId != kControlPlaneOwner)
                throw std::runtime_error("control-plane packet ID reservation conflicts with an existing allocation");
            pktIdPool_[i].used = true;
            pktIdPool_[i].ownerId = kControlPlaneOwner;
        }
    }

    // 2. Record reserved arbiter + per-port slot masks for routing/scheduling.
    reservedArbiterMask_ = __Runtime_res_reserved_arbiter_mask(gen);
    for (int p = 0; p < kNumPortTypes; ++p) {
        reservedSlotMask_[p][0] = __Runtime_res_reserved_slot_mask(gen, (uint8_t)p, /*is_master=*/0);
        reservedSlotMask_[p][1] = __Runtime_res_reserved_slot_mask(gen, (uint8_t)p, /*is_master=*/1);
    }

    const ControlShimPlacement &cp = ctrlPlacement_;
    int spineCol = cp.col >= 0 ? cp.col : (hasPartition() ? partitionStartCol_ : 0);
    if (cp.exclusive) {
        auto it = shimTiles_.find(TileCoord{0, spineCol});
        if (it == shimTiles_.end())
            throw std::runtime_error("control spine column has no shim DMA");
        if (!it->second->allocate(DMADIRECTION::MM2S, cp.mm2sCh, kControlPlaneOwner) ||
            !it->second->allocate(DMADIRECTION::S2MM, cp.s2mmCh, kControlPlaneOwner))
            throw std::runtime_error("control spine shim DMA reservation conflicts with a data-plane DataIO");
    }
    for (int row = 0; row < rows(); ++row) {
        for (int col = 0; col < cols(); ++col) {
            if (!isTileInPartition(row, col))
                continue;
            RoutingTile &routingTile = tile(row, col);
            if (routingTile.type() != TileType::Core)
                continue;
            for (PortDirection d : {PortDirection::West, PortDirection::East})
                for (PortRole r : {PortRole::Master, PortRole::Slave})
                    if (!routingTile.reservePortNumber(d, r, 0, kControlPlaneOwner))
                        throw std::runtime_error("control-plane stream port reservation conflicts with an existing route");
        }
    }
    reserveControlSpinePorts(gen, spineCol);
    if (cp.exclusive && cp.shimRow)
        reserveShimRowControl(spineCol);

    controlPlaneReserved_ = true;
    std::cout << "[ResourceMgr] control-plane resources reserved (gen=" << (int)gen << " pktidmask=0x" << std::hex
              << pmask << " arbmask=0x" << reservedArbiterMask_ << std::dec << " spine_col=" << spineCol
              << " mm2s_ch=" << cp.mm2sCh << " s2mm_ch=" << cp.s2mmCh
              << (cp.exclusive ? " exclusive" : " time-shared") << ")" << std::endl;
}

void ResourceMgr::reserveControlSpinePorts(rt_res_gen gen, int spineCol) {
    (void)gen;
    auto reserve = [&](RoutingTile &t, PortDirection d, PortRole r, int portNum) {
        if (!t.reservePortNumber(d, r, portNum, kControlPlaneOwner))
            throw std::runtime_error("control spine port reservation conflicts with an existing route");
    };
    for (int row = 0; row < rows(); ++row) {
        if (!isTileInPartition(row, spineCol))
            continue;
        RoutingTile &t = tile(row, spineCol);
        reserve(t, PortDirection::North, PortRole::Master, RT_RES_VFWD_PORT);
        reserve(t, PortDirection::North, PortRole::Slave, RT_RES_VRET_PORT);
        if (row != 0) {
            reserve(t, PortDirection::South, PortRole::Slave, RT_RES_VFWD_PORT);
            reserve(t, PortDirection::South, PortRole::Master, RT_RES_VRET_PORT);
        } else if (ctrlPlacement_.exclusive) {
            reserve(t, PortDirection::South, PortRole::Master,
                    (int)t.getPortnumFromPortIdx(PortDirection::South, PortRole::Master, ctrlPlacement_.mm2sCh));
            reserve(t, PortDirection::South, PortRole::Slave,
                    (int)t.getPortnumFromPortIdx(PortDirection::South, PortRole::Slave, ctrlPlacement_.s2mmCh));
        }
    }
}

void ResourceMgr::reserveShimRowControl(int spineCol) {
    auto it = shimTiles_.find(TileCoord{0, spineCol});
    if (it == shimTiles_.end())
        throw std::runtime_error("shim-row control spine column has no shim DMA");
    if (!it->second->allocate(DMADIRECTION::MM2S, RT_RES_SHIMROW_CH, kControlPlaneOwner) ||
        !it->second->allocate(DMADIRECTION::S2MM, RT_RES_SHIMROW_CH, kControlPlaneOwner))
        throw std::runtime_error("shim-row control DMA channel reservation conflicts with a data-plane DataIO");
    auto reserve = [&](RoutingTile &t, PortDirection d, PortRole r, int portNum) {
        if (!t.reservePortNumber(d, r, portNum, kControlPlaneOwner))
            throw std::runtime_error("shim-row control port reservation conflicts with an existing route");
    };
    if (isTileInPartition(0, spineCol)) {
        RoutingTile &spine = tile(0, spineCol);
        reserve(spine, PortDirection::South, PortRole::Master,
                (int)spine.getPortnumFromPortIdx(PortDirection::South, PortRole::Master, RT_RES_SHIMROW_CH));
        reserve(spine, PortDirection::South, PortRole::Slave,
                (int)spine.getPortnumFromPortIdx(PortDirection::South, PortRole::Slave, RT_RES_SHIMROW_CH));
        for (PortRole r : {PortRole::Master, PortRole::Slave})
            reserve(spine, PortDirection::East, r, RT_RES_SHIMROW_PORT);
    }
    for (int col = spineCol + 1; col < cols(); ++col) {
        if (!isTileInPartition(0, col))
            continue;
        RoutingTile &t = tile(0, col);
        for (PortDirection d : {PortDirection::West, PortDirection::East})
            for (PortRole r : {PortRole::Master, PortRole::Slave})
                reserve(t, d, r, RT_RES_SHIMROW_PORT);
    }
}

std::optional<ControlShimPlacement> ResourceMgr::findFreeControlChannels(int col) const {
    auto it = shimTiles_.find(TileCoord{0, col});
    if (it == shimTiles_.end())
        return std::nullopt;
    const ShimTile &shim = *it->second;
    auto mm2s = shim.freeChannels(DMADIRECTION::MM2S);
    auto s2mm = shim.freeChannels(DMADIRECTION::S2MM);
    if (mm2s.empty() || s2mm.empty())
        return std::nullopt;
    ControlShimPlacement p;
    p.col = col;
    p.mm2sCh = mm2s.back();
    p.s2mmCh = s2mm.back();
    p.exclusive = true;
    return p;
}

bool ResourceMgr::reserveControlShimBds(int col, bool shimRow) {
    if (col < 0 || col >= cols())
        return false;
    RoutingTile &shim = tile(0, col);
    bool ok = true;
    for (int bd = RT_RES_CTRL_BD_LO; bd <= RT_RES_CTRL_BD_HI; ++bd)
        ok &= shim.reserveBd(bd, kControlPlaneOwner);
    for (int bd = RT_RES_CTRL_ACK_BD_LO; bd <= RT_RES_CTRL_ACK_BD_HI; ++bd)
        ok &= shim.reserveBd(bd, kControlPlaneOwner);
    if (shimRow) {
        for (int bd = RT_RES_SHIMROW_BD_LO; bd <= RT_RES_SHIMROW_BD_HI; ++bd)
            ok &= shim.reserveBd(bd, kControlPlaneOwner);
        ok &= shim.reserveBd(RT_RES_SHIMROW_ACK_BD, kControlPlaneOwner);
    }
    return ok;
}

int ResourceMgr::reservedSlotMask(uint8_t port, uint8_t is_master) const {
    if (port >= kNumPortTypes || is_master > 1)
        return 0;
    return reservedSlotMask_[port][is_master];
}

std::optional<int> ResourceMgr::dataPlanePktArbiter() const {
    for (int arbiter = 0; arbiter < 8; ++arbiter)
        if ((reservedArbiterMask_ & (1u << arbiter)) == 0)
            return arbiter;
    return std::nullopt;
}

std::optional<int> ResourceMgr::dataPlanePktSlaveSlot(PortDirection port) const {
    int resourcePort = -1;
    switch (port) {
    case PortDirection::West:
        resourcePort = RT_RES_PORT_WEST;
        break;
    case PortDirection::East:
        resourcePort = RT_RES_PORT_EAST;
        break;
    case PortDirection::North:
        resourcePort = RT_RES_PORT_NORTH;
        break;
    case PortDirection::South:
        resourcePort = RT_RES_PORT_SOUTH;
        break;
    case PortDirection::Control:
        resourcePort = RT_RES_PORT_CTRL;
        break;
    default:
        return 0;
    }

    int mask = reservedSlotMask(static_cast<uint8_t>(resourcePort), 0);
    for (int slot = 0; slot < RT_RES_NUM_SLOTS; ++slot)
        if ((mask & (1 << slot)) == 0)
            return slot;
    return std::nullopt;
}
