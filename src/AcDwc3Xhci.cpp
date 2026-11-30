/*
 * Copyright (c) 2026, A64Core Contributors. All rights reserved.
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "AppleUSBXHCIBridge.hpp"
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODMACommand.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOWorkLoop.h>
#include <libkern/c++/OSArray.h>

static constexpr uint32_t kDwc3GctlOff         = 0xC110u;
static constexpr uint32_t kDwc3GstsOff         = 0xC118u;
static constexpr uint32_t kDwc3GsnpsidOff      = 0xC120u;
static constexpr uint32_t kDwc3GuctlOff        = 0xC12Cu;
static constexpr uint32_t kDwc3Gusb2PhyCfg0    = 0xC200u;
static constexpr uint32_t kDwc3Gusb3PipeCtl0   = 0xC2C0u;
static constexpr uint32_t kDwc3GfladjOff       = 0xC630u;
static constexpr uint32_t kDwc3GctlDsblClkGt   = (1u << 0);
static constexpr uint32_t kDwc3GctlDisScram    = (1u << 3);
static constexpr uint32_t kDwc3GctlScaleMask   = (3u << 4);
static constexpr uint32_t kDwc3GctlCoreRst     = (1u << 11);
static constexpr uint32_t kDwc3GctlPrtCapMask  = (3u << 12);
static constexpr uint32_t kDwc3GctlPrtCapHost  = (1u << 12);
static constexpr uint32_t kDwc3GctlPwrDnMask   = (0x1FFFu << 19);
static constexpr uint32_t kDwc3GctlPwrDnScale2 = (2u << 19);
static constexpr uint32_t kDwc3Gusb2Susphy     = (1u << 6);
static constexpr uint32_t kDwc3Gusb2EnblSlpm   = (1u << 8);
static constexpr uint32_t kDwc3Gusb2PhyRst     = (1u << 31);
static constexpr uint32_t kDwc3Gusb3Susphy     = (1u << 17);
static constexpr uint32_t kDwc3Gusb3UxExitPx   = (1u << 27);
static constexpr uint32_t kDwc3Gusb3PhyRst     = (1u << 31);

static constexpr uint32_t kBcrUsb30Prim      = 0x0000F000u;
static constexpr uint32_t kBcrUsb30Sec       = 0x00010000u;
static constexpr uint32_t kBcrUsb30Mp        = 0x000AB000u;
static constexpr uint64_t kQscratchOff       = 0x000F8800ULL;
static constexpr uint32_t kQscratchGenCfgOff = 0x08u;

extern "C" vm_offset_t ml_static_ptovirt (vm_offset_t paddr);

static void
FlushCacheRangeVa (uint64_t va, uint64_t len)
{
  if ((va == 0ULL) || (len == 0ULL)) {
    return;
  }

  uint64_t start = va & ~63ULL;
  uint64_t end   = (va + len + 63ULL) & ~63ULL;
  for (uint64_t p = start; p < end; p += 64ULL) {
    __asm__ volatile ("dc civac, %0" : : "r"(p) : "memory");
  }
  __asm__ volatile ("dsb sy" ::: "memory");
}

static void
FlushMemoryDescriptor (IOMemoryDescriptor *md, uint64_t offset, uint64_t length)
{
  if ((md == nullptr) || (length == 0ULL)) {
    return;
  }

  if (IOBufferMemoryDescriptor *bmd = OSDynamicCast (IOBufferMemoryDescriptor, md)) {
    uint64_t va = (uint64_t)(uintptr_t)bmd->getBytesNoCopy ();
    if (va != 0ULL) {
      FlushCacheRangeVa (va + offset, length);
      return;
    }
  }

  // Lock-free direct physical-map flush via ml_static_ptovirt() to avoid
  // createMappingInTask(kernel_task) / kernel_map lock deadlocks during paging I/O.
  uint64_t pos = 0ULL;
  while (pos < length) {
    IOByteCount segLen = 0;
    uint64_t    pa     = (uint64_t)md->getPhysicalSegment ((IOByteCount)(offset + pos), &segLen, kIOMemoryMapperNone);
    if ((pa == 0ULL) || (segLen == 0u)) {
      break;
    }
    uint64_t chunk = (uint64_t)segLen;
    if (chunk > (length - pos)) {
      chunk = length - pos;
    }
    uint64_t kv = (uint64_t)ml_static_ptovirt ((vm_offset_t)pa);
    if (kv != 0ULL) {
      uint64_t start = kv & ~63ULL;
      uint64_t end   = (kv + chunk + 63ULL) & ~63ULL;
      for (uint64_t p = start; p < end; p += 64ULL) {
        __asm__ volatile ("dc civac, %0" : : "r"(p) : "memory");
      }
    }
    pos += chunk;
  }
  __asm__ volatile ("dsb sy" ::: "memory");
}

static uint32_t gDirectDmaCount = 0;
static uint32_t gBounceDmaCount = 0;

static void
CopyFromMemDesc (IOMemoryDescriptor *md, uint64_t offset, void *dst, uint64_t len)
{
  if ((md == nullptr) || (dst == nullptr) || (len == 0ULL)) {
    return;
  }

  if (IOBufferMemoryDescriptor *bmd = OSDynamicCast (IOBufferMemoryDescriptor, md)) {
    uint8_t *va = (uint8_t *)bmd->getBytesNoCopy ();
    if ((va != nullptr) && ((offset + len) <= (uint64_t)bmd->getCapacity ())) {
      bcopy (va + offset, dst, (size_t)len);
      return;
    }
  }

  md->readBytes ((IOByteCount)offset, dst, (IOByteCount)len);
}

static void
CopyToMemDesc (IOMemoryDescriptor *md, uint64_t offset, const void *src, uint64_t len)
{
  if ((md == nullptr) || (src == nullptr) || (len == 0ULL)) {
    return;
  }

  if (IOBufferMemoryDescriptor *bmd = OSDynamicCast (IOBufferMemoryDescriptor, md)) {
    uint8_t *va = (uint8_t *)bmd->getBytesNoCopy ();
    if ((va != nullptr) && ((offset + len) <= (uint64_t)bmd->getCapacity ())) {
      bcopy (src, va + offset, (size_t)len);
      return;
    }
  }

  md->writeBytes ((IOByteCount)offset, src, (IOByteCount)len);
}

static constexpr uint64_t kAcBounceBufSize = 65536ULL; // 64 KiB Normal-NC bounce for small/unaligned transfers

// Custom IODMACommand for ARM64 non-coherent USB controllers on kernels where
// _flush_dcache / IOMemoryDescriptor::performOperation(kIOMemoryIncoherentIOFlush) are no-ops.
// - Cache-line-aligned transfers >= 4 KiB (all bulk/storage I/O) DMA directly into the
//   caller's cached pages with lock-free ml_static_ptovirt() `dc civac` + `dsb sy`.
// - Small (< 4 KiB) or unaligned transfers <= 64 KiB bounce through a Normal-NC buffer
//   to avoid false cache-line sharing with adjacent struct fields.
class AcNonCoherentDMACommand : public IODMACommand {
OSDeclareDefaultStructors (AcNonCoherentDMACommand)

  public : static AcNonCoherentDMACommand *create ();
  virtual void     free () override;
  virtual IOReturn setMemoryDescriptor (const IOMemoryDescriptor *mem, bool autoPrepare = true) override;
  virtual IOReturn clearMemoryDescriptor (bool complete = true) override;
  virtual IOReturn prepare (UInt64 offset = 0, UInt64 length = 0, bool prepareEntireMemory = false,
                            bool useBO = true) override;
  virtual IOReturn complete (bool invalidateCache = true, bool synchronize = true) override;

private:
  IOBufferMemoryDescriptor *mBounceBuf   = nullptr;
  uint8_t                  *mBounceVa    = nullptr;
  uint64_t                  mBouncePhys  = 0;
  uint64_t                  mBounceCap   = 0;
  IOMemoryDescriptor       *mOrigMem     = nullptr;
  IODirection               mOrigDir     = kIODirectionNone;
  uint64_t                  mPrepOff     = 0;
  uint64_t                  mPrepLen     = 0;
  bool                      mUsingBounce = false;
  bool                      mPrepped     = false;
  bool                      mCompleted   = false;
};

OSDefineMetaClassAndStructors (AcNonCoherentDMACommand, IODMACommand)

  AcNonCoherentDMACommand *AcNonCoherentDMACommand::create ()
{
  AcNonCoherentDMACommand *cmd = OSTypeAlloc (AcNonCoherentDMACommand);
  if (cmd == nullptr) {
    return nullptr;
  }

  if (!cmd->initWithSpecification (IODMACommand::OutputHost64, 64, 0x10000, IODMACommand::kUnmapped, 0, 1, nullptr,
                                   nullptr)) {
    cmd->release ();
    return nullptr;
  }

  // Non-contiguous 64 KiB Normal-NC bounce buffer for small/unaligned transfers.
  // Falls back to 4 KiB if allocation fails under memory pressure.
  uint64_t cap    = kAcBounceBufSize;
  cmd->mBounceBuf = IOBufferMemoryDescriptor::inTaskWithPhysicalMask (
    kernel_task, kIODirectionInOut | kIOMapWriteCombineCache, (mach_vm_size_t)cap, 0x0000007FFFFFF000ULL);
  if (cmd->mBounceBuf == nullptr) {
    cap             = 4096ULL;
    cmd->mBounceBuf = IOBufferMemoryDescriptor::inTaskWithPhysicalMask (
      kernel_task, kIODirectionInOut | kIOMapWriteCombineCache, (mach_vm_size_t)cap, 0x0000007FFFFFF000ULL);
  }
  if ((cmd->mBounceBuf == nullptr) || (cmd->mBounceBuf->prepare () != kIOReturnSuccess)) {
    cmd->release ();
    return nullptr;
  }

  cmd->mBounceVa   = (uint8_t *)cmd->mBounceBuf->getBytesNoCopy ();
  cmd->mBouncePhys = (uint64_t)cmd->mBounceBuf->getPhysicalSegment (0, nullptr);
  cmd->mBounceCap  = cap;
  if ((cmd->mBounceVa == nullptr) || (cmd->mBouncePhys == 0ULL)) {
    cmd->release ();
    return nullptr;
  }

  // One-time clean+invalidate to evict any stale cached lines before Normal-NC use.
  FlushCacheRangeVa ((uint64_t)(uintptr_t)cmd->mBounceVa, cap);
  return cmd;
}

void
AcNonCoherentDMACommand::free ()
{
  if (mOrigMem != nullptr) {
    if (mUsingBounce) {
      mOrigMem->complete (mOrigDir);
    }
    mOrigMem->release ();
    mOrigMem = nullptr;
  }

  if (mBounceBuf != nullptr) {
    mBounceBuf->complete ();
    mBounceBuf->release ();
    mBounceBuf = nullptr;
  }

  mBounceVa   = nullptr;
  mBouncePhys = 0;
  IODMACommand::free ();
}

IOReturn
AcNonCoherentDMACommand::setMemoryDescriptor (const IOMemoryDescriptor *mem, bool autoPrepare)
{
  if (mOrigMem != nullptr) {
    if (mUsingBounce) {
      mOrigMem->complete (mOrigDir);
    }
    mOrigMem->release ();
    mOrigMem = nullptr;
  }

  mUsingBounce = false;
  mPrepped     = false;
  mCompleted   = false;
  mPrepOff     = 0;
  mPrepLen     = 0;

  if (mem == nullptr) {
    return IODMACommand::setMemoryDescriptor (nullptr, false);
  }

  mOrigMem = const_cast<IOMemoryDescriptor *> (mem);
  mOrigMem->retain ();
  mOrigDir     = mOrigMem->getDirection ();
  uint64_t len = (uint64_t)mOrigMem->getLength ();

  // Use zero-copy direct DMA + explicit cache maintenance for cache-line-aligned
  // transfers >= 4 KiB (all bulk storage I/O), avoiding Normal-NC read stalls and memcpy.
  bool useDirect = (len > mBounceCap);
  if (!useDirect && (len >= 4096ULL) && ((len & 63ULL) == 0ULL)) {
    IOByteCount segLen = 0;
    uint64_t    pa0    = (uint64_t)mOrigMem->getPhysicalSegment (0, &segLen, kIOMemoryMapperNone);
    if ((pa0 != 0ULL) && ((pa0 & 63ULL) == 0ULL)) {
      useDirect = true;
    }
  }

  if (!useDirect && (len > 0ULL) && (len <= mBounceCap) && (mBounceBuf != nullptr)) {
    if (mOrigMem->prepare (mOrigDir) != kIOReturnSuccess) {
      mOrigMem->release ();
      mOrigMem = nullptr;
      return kIOReturnNotReady;
    }
    mUsingBounce = true;
    mPrepOff     = 0;
    mPrepLen     = len;
    mBounceBuf->setLength ((vm_size_t)len);
    gBounceDmaCount++;
    if (autoPrepare) {
      if (((mOrigDir & kIODirectionOut) != 0) || (mOrigDir == kIODirectionNone)) {
        CopyFromMemDesc (mOrigMem, 0, mBounceVa, len);
      }
      __asm__ volatile ("dsb sy" ::: "memory");
      mPrepped = true;
    }
    return IODMACommand::setMemoryDescriptor (mBounceBuf, autoPrepare);
  }

  gDirectDmaCount++;
  IOReturn kr = IODMACommand::setMemoryDescriptor (mem, autoPrepare);
  if ((kr == kIOReturnSuccess) && autoPrepare && (len > 0ULL)) {
    mPrepOff = 0;
    mPrepLen = len;
    FlushMemoryDescriptor (mOrigMem, 0, len);
    mPrepped = true;
  }

  return kr;
}

IOReturn
AcNonCoherentDMACommand::prepare (UInt64 offset, UInt64 length, bool prepareEntireMemory, bool useBO)
{
  mCompleted      = false;
  uint64_t newOff = offset;
  uint64_t newLen = length;
  if (mOrigMem != nullptr) {
    uint64_t total = (uint64_t)mOrigMem->getLength ();
    newLen         = (length != 0ULL) ? length : ((offset < total) ? (total - offset) : 0ULL);
  }

  bool needPrep = !mPrepped || (newOff != mPrepOff) || (newLen != mPrepLen);
  mPrepOff      = newOff;
  mPrepLen      = newLen;

  if (mUsingBounce && (mOrigMem != nullptr)) {
    if (needPrep && ((mPrepOff + mPrepLen) <= mBounceCap) && (mPrepLen > 0ULL)) {
      if (((mOrigDir & kIODirectionOut) != 0) || (mOrigDir == kIODirectionNone)) {
        CopyFromMemDesc (mOrigMem, mPrepOff, mBounceVa + mPrepOff, mPrepLen);
      }
      __asm__ volatile ("dsb sy" ::: "memory");
      mPrepped = true;
    }
    return IODMACommand::prepare (offset, length, prepareEntireMemory, useBO);
  }

  IOReturn kr = IODMACommand::prepare (offset, length, prepareEntireMemory, useBO);
  if ((kr == kIOReturnSuccess) && needPrep && (mOrigMem != nullptr) && (mPrepLen > 0ULL)) {
    FlushMemoryDescriptor (mOrigMem, mPrepOff, mPrepLen);
    mPrepped = true;
  }

  return kr;
}

IOReturn
AcNonCoherentDMACommand::complete (bool invalidateCache, bool synchronize)
{
  IOReturn kr = IODMACommand::complete (invalidateCache, synchronize);
  mPrepped    = false;
  if (!mCompleted && (mOrigMem != nullptr) && (mPrepLen > 0ULL)) {
    mCompleted = true;
    __asm__ volatile ("dsb sy" ::: "memory");
    if (((mOrigDir & kIODirectionIn) != 0) || (mOrigDir == kIODirectionNone)) {
      if (mUsingBounce) {
        CopyToMemDesc (mOrigMem, mPrepOff, mBounceVa + mPrepOff, mPrepLen);
      } else {
        FlushMemoryDescriptor (mOrigMem, mPrepOff, mPrepLen);
      }
    }
  }

  return kr;
}

IOReturn
AcNonCoherentDMACommand::clearMemoryDescriptor (bool autoComplete)
{
  if (autoComplete && !mCompleted) {
    (void)complete (true, true);
  }

  IOReturn kr = IODMACommand::clearMemoryDescriptor (false);
  if (mOrigMem != nullptr) {
    if (mUsingBounce) {
      mOrigMem->complete (mOrigDir);
    }
    mOrigMem->release ();
    mOrigMem = nullptr;
  }

  mUsingBounce = false;
  mPrepped     = false;
  mCompleted   = false;
  mPrepOff     = 0;
  mPrepLen     = 0;
  return kr;
}

static bool
ReadPropU32 (IOService *provider, const char *name, uint32_t &outVal)
{
  OSObject *obj = provider->getProperty (name);
  if (obj == nullptr) {
    return false;
  }

  if (OSData *data = OSDynamicCast (OSData, obj)) {
    if (data->getLength () >= 4u) {
      outVal = *(const uint32_t *)data->getBytesNoCopy ();
      return true;
    }
  } else if (OSNumber *num = OSDynamicCast (OSNumber, obj)) {
    outVal = num->unsigned32BitValue ();
    return true;
  }

  return false;
}

static bool
ReadPropU64 (IOService *provider, const char *name, uint64_t &outVal)
{
  OSObject *obj = provider->getProperty (name);
  if (obj == nullptr) {
    return false;
  }

  if (OSData *data = OSDynamicCast (OSData, obj)) {
    if (data->getLength () >= 8u) {
      outVal = *(const uint64_t *)data->getBytesNoCopy ();
      return true;
    }
  } else if (OSNumber *num = OSDynamicCast (OSNumber, obj)) {
    outVal = num->unsigned64BitValue ();
    return true;
  }

  return false;
}

static void
EnablePciEcamIfConfigured (IOService *provider)
{
  uint64_t ecamPa = 0;
  if (!ReadPropU64 (provider, "pci-ecam", ecamPa) || (ecamPa == 0ULL)) {
    return;
  }

  IOMemoryDescriptor *desc =
    IOMemoryDescriptor::withPhysicalAddress ((IOPhysicalAddress)ecamPa, 0x1000u, kIODirectionInOut);
  if (desc == nullptr) {
    return;
  }

  IOMemoryMap *map = desc->map (kIOMapInhibitCache);
  if (map != nullptr) {
    volatile uint32_t *cfg    = (volatile uint32_t *)(uintptr_t)map->getVirtualAddress ();
    uint32_t           id     = cfg[0];
    uint32_t           cmdSts = cfg[1];
    uint32_t           newCmd = (cmdSts & 0xFFFFu) | 0x0006u; // MEM_EN | BUS_MASTER
    newCmd &= ~(1u << 10);                                    // Clear INTx_DISABLE
    cfg[1] = newCmd;
    __asm__ volatile ("dsb sy" ::: "memory");
    IOLog ("AcDwc3Xhci: %s PCI ECAM 0x%llx id=0x%08x cmd 0x%04x -> 0x%04x\n", provider->getName (),
           (unsigned long long)ecamPa, id, cmdSts & 0xFFFFu, cfg[1] & 0xFFFFu);
    map->release ();
  }

  desc->release ();
}

class AcDwc3Xhci : public AppleUSBXHCI {
OSDeclareDefaultStructors (AcDwc3Xhci)

  public : virtual bool init (OSDictionary *properties = nullptr) override;
  virtual bool          start (IOService *provider) override;
  virtual void          stop (IOService *provider) override;
  virtual void          free () override;
  virtual IODMACommand *getDMACommand (unsigned int options, unsigned int alignment) override;
  virtual void          returnDMACommand (IODMACommand *cmd) override;
  virtual bool          primaryFilterInterrupt (IOFilterInterruptEventSource *source) override;
  virtual void          primaryInterrupt (IOInterruptEventSource *source, int count) override;

  // Implementations for the 11 non-exported base class virtual methods
  virtual void     applyAllTunables () override;
  virtual uint32_t getBusNumber () const override;
  virtual uint16_t regRead16 (unsigned long long base, unsigned int offset) override;
  virtual uint32_t regRead32 (unsigned long long base, unsigned int offset) override;
  virtual uint64_t regRead64 (unsigned long long base, unsigned int offset) override;
  virtual void     regWrite32 (unsigned long long base, unsigned int offset, unsigned int value) override;
  virtual void     regWrite64 (unsigned long long base, unsigned int offset, unsigned long long value) override;
  virtual void     regOr32 (unsigned long long base, unsigned int offset, unsigned int value) override;
  virtual void     regOr64 (unsigned long long base, unsigned int offset, unsigned long long value) override;
  virtual void     regAnd32 (unsigned long long base, unsigned int offset, unsigned int value) override;
  virtual void     regAnd64 (unsigned long long base, unsigned int offset, unsigned long long value) override;

private:
  IOSimpleLock       *mRegLock        = nullptr;
  IOLock             *mDmaPoolLock    = nullptr;
  OSArray            *mDmaPool        = nullptr;
  bool                mNonCoherent    = false;
  IOMemoryMap        *mRtMap          = nullptr;
  uint64_t            mMmioBase       = 0;
  uint64_t            mRtBase         = 0;
  uint32_t            mCapLen         = 0;
  uint32_t            mMaxIntrs       = 0;
  uint32_t            mPreCapLen      = 0;
  uint32_t            mPreMaxIntrs    = 0;
  uint32_t            mPreRtsOff      = 0;
  uint32_t            mFallbackMs     = 0;
  uint32_t            mTickCount      = 0;
  uint32_t            mIman0Stuck     = 0;
  bool                mHseLogged      = false;
  uint32_t            mKickCount[3]   = {0, 0, 0};
  uint32_t            mLastActiveTick = 0;
  uint32_t            mLastKickSum    = 0;
  uint64_t            mLastErdp0      = 0;
  uint64_t            mLastErdp1      = 0;
  uint32_t            mLateDiagCount  = 0;
  IOTimerEventSource *mFallbackTmr    = nullptr;

  bool        prepareQcomClocks (IOService *provider);
  void        resetQcomDwc3Bcr (IOService *provider);
  void        prepareQcomPhys (IOService *provider);
  void        quiesceLegacyXhci (IOService *provider);
  bool        prepareArmSmmu (IOService *provider);
  void        prepareDwc3HostMode (IOService *provider);
  void        finishDwc3PostPhy (IOService *provider);
  void        startIrqFallbackTimer (IOService *provider);
  static void irqFallbackAction (OSObject *owner, IOTimerEventSource *sender);
};

OSDefineMetaClassAndStructors (AcDwc3Xhci, AppleUSBXHCI)

  bool AcDwc3Xhci::init (OSDictionary *properties)
{
  if (!AppleUSBXHCI::init (properties)) {
    return false;
  }

  mRegLock     = IOSimpleLockAlloc ();
  mDmaPoolLock = IOLockAlloc ();
  mDmaPool     = OSArray::withCapacity (16);
  return (mRegLock != nullptr) && (mDmaPoolLock != nullptr) && (mDmaPool != nullptr);
}

void
AcDwc3Xhci::stop (IOService *provider)
{
  if (mFallbackTmr != nullptr) {
    mFallbackTmr->cancelTimeout ();
    if (IOWorkLoop *wl = getWorkLoop ()) {
      wl->removeEventSource (mFallbackTmr);
    }
    mFallbackTmr->release ();
    mFallbackTmr = nullptr;
  }

  if (mRtMap != nullptr) {
    mRtMap->release ();
    mRtMap  = nullptr;
    mRtBase = 0;
  }

  AppleUSBXHCI::stop (provider);
}

void
AcDwc3Xhci::free ()
{
  if (mDmaPool != nullptr) {
    mDmaPool->release ();
    mDmaPool = nullptr;
  }

  if (mDmaPoolLock != nullptr) {
    IOLockFree (mDmaPoolLock);
    mDmaPoolLock = nullptr;
  }

  if (mRtMap != nullptr) {
    mRtMap->release ();
    mRtMap = nullptr;
  }

  if (mRegLock != nullptr) {
    IOSimpleLockFree (mRegLock);
    mRegLock = nullptr;
  }

  AppleUSBXHCI::free ();
}

IODMACommand *
AcDwc3Xhci::getDMACommand (unsigned int options, unsigned int alignment)
{
  if (!mNonCoherent) {
    return AppleUSBXHCI::getDMACommand (options, alignment);
  }

  IOLockLock (mDmaPoolLock);
  unsigned int count = mDmaPool->getCount ();
  if (count > 0u) {
    IODMACommand *cmd = OSDynamicCast (IODMACommand, mDmaPool->getObject (count - 1u));
    if (cmd != nullptr) {
      cmd->retain ();
    }
    mDmaPool->removeObject (count - 1u);
    IOLockUnlock (mDmaPoolLock);
    return cmd;
  }
  IOLockUnlock (mDmaPoolLock);

  return AcNonCoherentDMACommand::create ();
}

void
AcDwc3Xhci::returnDMACommand (IODMACommand *cmd)
{
  if (cmd == nullptr) {
    return;
  }

  if (AcNonCoherentDMACommand *nc = OSDynamicCast (AcNonCoherentDMACommand, cmd)) {
    (void)nc->clearMemoryDescriptor (false);
    IOLockLock (mDmaPoolLock);
    if ((mDmaPool != nullptr) && (mDmaPool->getCount () < 16u)) {
      mDmaPool->setObject (nc);
    }
    IOLockUnlock (mDmaPoolLock);
    nc->release ();
    return;
  }

  AppleUSBXHCI::returnDMACommand (cmd);
}

bool
AcDwc3Xhci::primaryFilterInterrupt (IOFilterInterruptEventSource *source)
{
  // On single-IRQ platforms where AppleUSBXHCI only registered _interruptSource[0]
  // (no dedicated _interruptSource[1] at +3720 for ioInterrupter), route through
  // AppleUSBXHCI::filterOccurred() so IMAN0/IMAN1/IMAN2 are all acknowledged in
  // hardware IRQ context without storming or waiting on the fallback timer.
  if (*(void **)((uint8_t *)this + 3720u) == nullptr) {
    return AppleUSBXHCI::filterOccurred (source);
  }
  return AppleUSBXHCI::primaryFilterInterrupt (source);
}

void
AcDwc3Xhci::primaryInterrupt (IOInterruptEventSource *source, int count)
{
  AppleUSBXHCI::primaryInterrupt (source, count);
  if (*(void **)((uint8_t *)this + 3720u) == nullptr) {
    AppleUSBXHCI::ioInterrupt (nullptr, count);
    AppleUSBXHCI::isochronousInterrupt (source, count);
  }
}

void
AcDwc3Xhci::irqFallbackAction (OSObject *owner, IOTimerEventSource *sender)
{
  AcDwc3Xhci *self = OSDynamicCast (AcDwc3Xhci, owner);
  if ((self == nullptr) || (self->mRtBase == 0ULL)) {
    return;
  }

  uint32_t cmd = (self->mMmioBase != 0ULL) ? self->regRead32 (self->mMmioBase, self->mCapLen + 0x00u) : 0u;
  uint32_t sts = (self->mMmioBase != 0ULL) ? self->regRead32 (self->mMmioBase, self->mCapLen + 0x04u) : 0u;
  if ((sts != 0xFFFFFFFFu) && ((sts & 0x4u) != 0u) && !self->mHseLogged) {
    self->mHseLogged = true;
    IOLog ("AcDwc3Xhci: WARNING Host System Error (USBSTS=0x%x)\n", sts);
  }

  // Skip polling while controller is halted, in reset, or power-gated (RS=0 or HCH=1).
  if ((cmd != 0xFFFFFFFFu) && ((cmd & 0x1u) != 0u) && ((sts & 0x1u) == 0u)) {
    bool     needKick = false;
    uint32_t limit    = (self->mMaxIntrs > 8u) ? 8u : self->mMaxIntrs;

    // Interrupter 0 is wired to the hardware IRQ line: only kick if IMAN0.IP stays
    // stuck across >= 3 consecutive ticks (>= 6ms) to avoid racing with hardware IRQs.
    uint32_t iman0 = self->regRead32 (self->mRtBase, 0x20u);
    if ((iman0 & 0x3u) == 0x3u) {
      self->mIman0Stuck++;
      if (self->mIman0Stuck >= 3u) {
        self->mIman0Stuck = 0u;
        self->mKickCount[0]++;
        needKick = true;
      }
    } else {
      self->mIman0Stuck = 0u;
    }

    // Secondary interrupters (1..N-1) may not be wired on single-IRQ platforms.
    for (uint32_t i = 1u; i < limit; i++) {
      uint32_t iman = self->regRead32 (self->mRtBase, 0x20u + i * 0x20u);
      if ((iman & 0x3u) == 0x3u) { // IE=1 && IP=1
        if (i < 3u) {
          self->mKickCount[i]++;
        }
        needKick = true;
      }
    }

    if (needKick) {
      self->manuallyProcessInterrupts ();
    }
  }

  self->mTickCount++;
  uint32_t kickSum = self->mKickCount[0] + self->mKickCount[1] + self->mKickCount[2];
  if (((self->mTickCount == 500u) || (self->mTickCount == 1500u)) && (self->mMmioBase != 0ULL) && (kickSum != 0u)) {
    uint32_t psc1         = self->regRead32 (self->mMmioBase, self->mCapLen + 0x400u);
    uint32_t psc2         = self->regRead32 (self->mMmioBase, self->mCapLen + 0x410u);
    uint32_t iman0        = self->regRead32 (self->mRtBase, 0x20u);
    uint32_t iman1        = self->regRead32 (self->mRtBase, 0x40u);
    uint64_t erdp0        = self->regRead64 (self->mRtBase, 0x38u);
    uint64_t erdp1        = self->regRead64 (self->mRtBase, 0x58u);
    self->mLastActiveTick = self->mTickCount;
    self->mLastKickSum    = kickSum;
    self->mLastErdp0      = erdp0;
    self->mLastErdp1      = erdp1;
    IOLog ("AcDwc3Xhci: diag t=%u kicks=[%u,%u,%u] dma=[%u,%u] sts=0x%x psc=[0x%x,0x%x] iman=[0x%x,0x%x]\n",
           self->mTickCount, self->mKickCount[0], self->mKickCount[1], self->mKickCount[2], gDirectDmaCount,
           gBounceDmaCount, sts, psc1, psc2, iman0, iman1);
    if (OSDictionary *smmuMatch = IOService::serviceMatching ("AcArmSmmu")) {
      if (IOService *smmu = IOService::copyMatchingService (smmuMatch)) {
        (void)smmu->callPlatformFunction ("AcSmmuLogFaults", false, nullptr, nullptr, nullptr, nullptr);
        smmu->release ();
      }
      smmuMatch->release ();
    }
  } else if ((self->mTickCount > 1500u) && ((self->mTickCount % 500u) == 0u) && (self->mMmioBase != 0ULL) &&
             (kickSum != 0u)) {
    uint64_t erdp0 = self->regRead64 (self->mRtBase, 0x38u);
    uint64_t erdp1 = self->regRead64 (self->mRtBase, 0x58u);
    if ((kickSum != self->mLastKickSum) || (erdp0 != self->mLastErdp0) || (erdp1 != self->mLastErdp1)) {
      self->mLastActiveTick = self->mTickCount;
      self->mLastKickSum    = kickSum;
      self->mLastErdp0      = erdp0;
      self->mLastErdp1      = erdp1;
      self->mLateDiagCount  = 0u;
    } else if (((self->mTickCount - self->mLastActiveTick) >= 5000u) && (self->mLateDiagCount < 3u)) {
      self->mLastActiveTick = self->mTickCount;
      self->mLateDiagCount++;
      uint32_t iman0 = self->regRead32 (self->mRtBase, 0x20u);
      uint32_t iman1 = self->regRead32 (self->mRtBase, 0x40u);
      IOLog ("AcDwc3Xhci: idle t=%u kicks=[%u,%u,%u] dma=[%u,%u] sts=0x%x iman=[0x%x,0x%x] erdp=[0x%llx,0x%llx]\n",
             self->mTickCount, self->mKickCount[0], self->mKickCount[1], self->mKickCount[2], gDirectDmaCount,
             gBounceDmaCount, sts, iman0, iman1, (unsigned long long)erdp0, (unsigned long long)erdp1);
      if (OSDictionary *smmuMatch = IOService::serviceMatching ("AcArmSmmu")) {
        if (IOService *smmu = IOService::copyMatchingService (smmuMatch)) {
          (void)smmu->callPlatformFunction ("AcSmmuLogFaults", false, nullptr, nullptr, nullptr, nullptr);
          smmu->release ();
        }
        smmuMatch->release ();
      }
    }
  }

  if (sender != nullptr) {
    sender->setTimeoutMS (self->mFallbackMs);
  }
}

void
AcDwc3Xhci::startIrqFallbackTimer (IOService *provider)
{
  uint32_t ms = 0;
  if (!ReadPropU32 (provider, "irq-fallback-ms", ms) || (ms == 0u)) {
    return;
  }

  mRtMap = provider->mapDeviceMemoryWithIndex (0);
  if (mRtMap == nullptr) {
    return;
  }

  uint64_t va       = (uint64_t)mRtMap->getVirtualAddress ();
  uint32_t cap0     = regRead32 (va, 0x00u);
  uint32_t hcs1     = regRead32 (va, 0x04u);
  uint32_t rts      = regRead32 (va, 0x18u) & ~0x1Fu;
  uint32_t capLen   = cap0 & 0xFFu;
  uint32_t maxIntrs = (hcs1 >> 8) & 0x7FFu;
  bool     usedPre  = false;
  if ((cap0 == 0u) || (cap0 == 0xFFFFFFFFu) || (rts == 0u) || (maxIntrs == 0u)) {
    // AppleUSBXHCI::start() can return while an async HCRST / power-state transition
    // is still in flight; fall back to the read-only capability registers cached before start.
    capLen   = mPreCapLen;
    maxIntrs = mPreMaxIntrs;
    rts      = mPreRtsOff;
    usedPre  = true;
  }

  mMaxIntrs = maxIntrs;
  if ((capLen == 0u) || (rts == 0u) || (rts + 0x120u > mRtMap->getLength ()) || (mMaxIntrs == 0u)) {
    mRtMap->release ();
    mRtMap = nullptr;
    return;
  }

  mMmioBase   = va;
  mCapLen     = capLen;
  mRtBase     = va + rts;
  mFallbackMs = ms;

  IOWorkLoop *wl = getWorkLoop ();
  if (wl == nullptr) {
    mRtMap->release ();
    mRtMap  = nullptr;
    mRtBase = 0;
    return;
  }

  mFallbackTmr = IOTimerEventSource::timerEventSource (this, &AcDwc3Xhci::irqFallbackAction);
  if (mFallbackTmr == nullptr) {
    mRtMap->release ();
    mRtMap  = nullptr;
    mRtBase = 0;
    return;
  }

  if (wl->addEventSource (mFallbackTmr) != kIOReturnSuccess) {
    mFallbackTmr->release ();
    mFallbackTmr = nullptr;
    mRtMap->release ();
    mRtMap  = nullptr;
    mRtBase = 0;
    return;
  }

  mFallbackTmr->setTimeoutMS (mFallbackMs);
  IOLog ("AcDwc3Xhci: %s secondary-interrupter fallback timer active (%ums, rts=0x%x, maxIntrs=%u%s)\n",
         provider->getName (), mFallbackMs, rts, mMaxIntrs, usedPre ? ", cached" : "");
}

void
AcDwc3Xhci::applyAllTunables ()
{
}

uint32_t
AcDwc3Xhci::getBusNumber () const
{
  return *(const uint32_t *)((const uint8_t *)this + 1216u);
}

uint16_t
AcDwc3Xhci::regRead16 (unsigned long long base, unsigned int offset)
{
  uint32_t aligned = offset & ~3u;
  uint32_t val     = *(volatile uint32_t *)(uintptr_t)(base + aligned);
  __asm__ volatile ("dsb ld" ::: "memory");
  if ((offset & 2u) != 0u) {
    val >>= 16;
  }
  return (uint16_t)(val & 0xFFFFu);
}

uint32_t
AcDwc3Xhci::regRead32 (unsigned long long base, unsigned int offset)
{
  uint32_t val = *(volatile uint32_t *)(uintptr_t)(base + offset);
  __asm__ volatile ("dsb ld" ::: "memory");
  return val;
}

uint64_t
AcDwc3Xhci::regRead64 (unsigned long long base, unsigned int offset)
{
  uint32_t lo = *(volatile uint32_t *)(uintptr_t)(base + offset);
  uint32_t hi = *(volatile uint32_t *)(uintptr_t)(base + offset + 4u);
  __asm__ volatile ("dsb ld" ::: "memory");
  return ((uint64_t)hi << 32) | (uint64_t)lo;
}

void
AcDwc3Xhci::regWrite32 (unsigned long long base, unsigned int offset, unsigned int value)
{
  // Drain Normal-NC (WIMG_WCOMB) TRB/context write-combining buffers to DRAM BEFORE
  // ringing xHCI doorbells or updating control/ring registers.
  __asm__ volatile ("dsb sy" ::: "memory");
  *(volatile uint32_t *)(uintptr_t)(base + offset) = value;
  __asm__ volatile ("dsb sy" ::: "memory");
}

void
AcDwc3Xhci::regWrite64 (unsigned long long base, unsigned int offset, unsigned long long value)
{
  __asm__ volatile ("dsb sy" ::: "memory");
  *(volatile uint32_t *)(uintptr_t)(base + offset)      = (uint32_t)(value & 0xFFFFFFFFULL);
  *(volatile uint32_t *)(uintptr_t)(base + offset + 4u) = (uint32_t)(value >> 32);
  __asm__ volatile ("dsb sy" ::: "memory");
}

void
AcDwc3Xhci::regOr32 (unsigned long long base, unsigned int offset, unsigned int value)
{
  IOInterruptState st = IOSimpleLockLockDisableInterrupt (mRegLock);
  uint32_t         v  = regRead32 (base, offset);
  regWrite32 (base, offset, v | value);
  IOSimpleLockUnlockEnableInterrupt (mRegLock, st);
}

void
AcDwc3Xhci::regOr64 (unsigned long long base, unsigned int offset, unsigned long long value)
{
  IOInterruptState st = IOSimpleLockLockDisableInterrupt (mRegLock);
  uint64_t         v  = regRead64 (base, offset);
  regWrite64 (base, offset, v | value);
  IOSimpleLockUnlockEnableInterrupt (mRegLock, st);
}

void
AcDwc3Xhci::regAnd32 (unsigned long long base, unsigned int offset, unsigned int value)
{
  IOInterruptState st = IOSimpleLockLockDisableInterrupt (mRegLock);
  uint32_t         v  = regRead32 (base, offset);
  regWrite32 (base, offset, v & value);
  IOSimpleLockUnlockEnableInterrupt (mRegLock, st);
}

void
AcDwc3Xhci::regAnd64 (unsigned long long base, unsigned int offset, unsigned long long value)
{
  IOInterruptState st = IOSimpleLockLockDisableInterrupt (mRegLock);
  uint64_t         v  = regRead64 (base, offset);
  regWrite64 (base, offset, v & value);
  IOSimpleLockUnlockEnableInterrupt (mRegLock, st);
}

bool
AcDwc3Xhci::prepareQcomClocks (IOService *provider)
{
  uint32_t usbIdx = 0;
  if (!ReadPropU32 (provider, "qcom-usb-index", usbIdx)) {
    return true;
  }

  OSDictionary *match = IOService::serviceMatching ("AcQcomGcc");
  if (match == nullptr) {
    return false;
  }

  IOService *gcc = IOService::waitForMatchingService (match, 5000000000ULL);
  match->release ();
  if (gcc == nullptr) {
    IOLog ("AcDwc3Xhci: timed out waiting for AcQcomGcc (usb_%u)\n", usbIdx);
    return false;
  }

  IOReturn kr =
    gcc->callPlatformFunction ("AcGccEnableUsb", true, (void *)(uintptr_t)usbIdx, nullptr, nullptr, nullptr);
  gcc->release ();
  IOLog ("AcDwc3Xhci: AcGccEnableUsb(%u) -> 0x%x\n", usbIdx, kr);
  return (kr == kIOReturnSuccess);
}

void
AcDwc3Xhci::resetQcomDwc3Bcr (IOService *provider)
{
  uint32_t usbIdx = 0;
  if (!ReadPropU32 (provider, "qcom-usb-index", usbIdx) || (usbIdx >= 3u)) {
    return;
  }

  uint32_t bcrReg = (usbIdx == 0u) ? kBcrUsb30Prim : ((usbIdx == 1u) ? kBcrUsb30Sec : kBcrUsb30Mp);

  // Snapshot QSCRATCH_GENERAL_CFG before BCR reset
  uint64_t qscratchPa = 0;
  uint32_t qscPre     = 0xFFFFFFFFu;
  if (IOMemoryMap *m0 = provider->mapDeviceMemoryWithIndex (0)) {
    qscratchPa = (uint64_t)m0->getPhysicalAddress () + kQscratchOff;
    m0->release ();
  }

  IOMemoryDescriptor *qscDesc = nullptr;
  IOMemoryMap        *qscMap  = nullptr;
  if (qscratchPa != 0ULL) {
    uint64_t alignedPa = qscratchPa & ~0x3FFFULL;
    uint32_t pageOff   = (uint32_t)(qscratchPa - alignedPa);
    qscDesc = IOMemoryDescriptor::withPhysicalAddress ((IOPhysicalAddress)alignedPa, 0x4000u, kIODirectionInOut);
    if (qscDesc != nullptr) {
      qscMap = qscDesc->map (kIOMapInhibitCache);
      if (qscMap != nullptr) {
        qscPre = regRead32 ((uint64_t)qscMap->getVirtualAddress () + pageOff, kQscratchGenCfgOff);
      }
    }
  }

  OSDictionary *match = IOService::serviceMatching ("AcQcomGcc");
  if (match != nullptr) {
    IOService *gcc = IOService::waitForMatchingService (match, 5000000000ULL);
    match->release ();
    if (gcc != nullptr) {
      // Pulse controller GCC BCR reset and re-enable USB clocks.
      (void)gcc->callPlatformFunction ("AcGccSetReset", true, (void *)(uintptr_t)bcrReg, (void *)1u, nullptr, nullptr);
      IODelay (200);
      (void)gcc->callPlatformFunction ("AcGccSetReset", true, (void *)(uintptr_t)bcrReg, (void *)0u, nullptr, nullptr);
      IODelay (200);
      (void)gcc->callPlatformFunction ("AcGccEnableUsb", true, (void *)(uintptr_t)usbIdx, nullptr, nullptr, nullptr);
      gcc->release ();
    }
  }

  uint32_t qscPost = 0xFFFFFFFFu;
  if (qscMap != nullptr) {
    uint64_t alignedPa = qscratchPa & ~0x3FFFULL;
    uint32_t pageOff   = (uint32_t)(qscratchPa - alignedPa);
    qscPost            = regRead32 ((uint64_t)qscMap->getVirtualAddress () + pageOff, kQscratchGenCfgOff);
    qscMap->release ();
  }
  if (qscDesc != nullptr) {
    qscDesc->release ();
  }

  IOLog ("AcDwc3Xhci: %s BCR 0x%x reset done (qscratch_gen 0x%x -> 0x%x)\n", provider->getName (), bcrReg, qscPre,
         qscPost);
}

void
AcDwc3Xhci::prepareQcomPhys (IOService *provider)
{
  uint32_t usbIdx = 0;
  if (!ReadPropU32 (provider, "qcom-usb-index", usbIdx) || (usbIdx >= 3u)) {
    return;
  }

  OSDictionary *match = IOService::serviceMatching ("AcQcomUsbPhy");
  if (match == nullptr) {
    return;
  }

  IOService *phy = IOService::waitForMatchingService (match, 5000000000ULL);
  match->release ();
  if (phy == nullptr) {
    IOLog ("AcDwc3Xhci: timed out waiting for AcQcomUsbPhy (usb_%u)\n", usbIdx);
    return;
  }

  IOReturn kr =
    phy->callPlatformFunction ("AcUsbPhyInitPort", true, (void *)(uintptr_t)usbIdx, nullptr, nullptr, nullptr);
  phy->release ();
  IOLog ("AcDwc3Xhci: AcUsbPhyInitPort(%u) -> 0x%x\n", usbIdx, kr);
}

bool
AcDwc3Xhci::prepareArmSmmu (IOService *provider)
{
  uint32_t sid = 0;
  if (!ReadPropU32 (provider, "stream-id", sid)) {
    return true;
  }

  OSDictionary *match = IOService::serviceMatching ("AcArmSmmu");
  if (match == nullptr) {
    return false;
  }

  IOService *smmu = IOService::waitForMatchingService (match, 5000000000ULL);
  match->release ();
  if (smmu == nullptr) {
    IOLog ("AcDwc3Xhci: timed out waiting for AcArmSmmu (sid=0x%x)\n", sid);
    return false;
  }

  IOReturn kr =
    smmu->callPlatformFunction ("AcSmmuBindStream", true, (void *)(uintptr_t)sid, nullptr, nullptr, nullptr);
  IOLog ("AcDwc3Xhci: AcSmmuBindStream(0x%x) -> 0x%x\n", sid, kr);

  IOMapper *mapper = nullptr;
  if ((kr == kIOReturnSuccess) &&
      (smmu->callPlatformFunction ("AcSmmuGetMapper", true, (void *)&mapper, nullptr, nullptr, nullptr) ==
       kIOReturnSuccess) &&
      (mapper != nullptr)) {
    *(IOMapper **)((uint8_t *)this + 1336u) = mapper;
    IOLog ("AcDwc3Xhci: %s attached AcSmmuMapper (4K SMMU IOVA + WCOMB dc civac)\n", provider->getName ());
  }

  smmu->release ();
  return (kr == kIOReturnSuccess);
}

void
AcDwc3Xhci::quiesceLegacyXhci (IOService *provider)
{
  IOMemoryMap *map = provider->mapDeviceMemoryWithIndex (0);
  if (map == nullptr) {
    return;
  }

  if (map->getLength () >= 0x100u) {
    uint64_t base   = (uint64_t)map->getVirtualAddress ();
    uint32_t cap0   = regRead32 (base, 0x00u);
    uint32_t capLen = cap0 & 0xFFu;
    if ((cap0 != 0xFFFFFFFFu) && (cap0 != 0u) && (capLen >= 0x20u) && ((capLen + 0x20u) <= map->getLength ())) {
      uint32_t usbcmd = regRead32 (base, capLen + 0x00u);
      uint32_t usbsts = regRead32 (base, capLen + 0x04u);
      if (((usbcmd & 0x5u) != 0u) || ((usbsts & 0x1u) == 0u)) {
        // Stop any residual UEFI xHCI DMA and interrupts BEFORE switching SMMU SMR/S2CR.
        regWrite32 (base, capLen + 0x00u, usbcmd & ~0x5u);
        for (uint32_t i = 0; i < 200u; i++) {
          if ((regRead32 (base, capLen + 0x04u) & 0x1u) != 0u) {
            break;
          }
          IODelay (100);
        }
        uint32_t postSts = regRead32 (base, capLen + 0x04u);
        if ((postSts & 0x1Cu) != 0u) {
          regWrite32 (base, capLen + 0x04u, postSts & 0x1Cu);
        }
        IOLog ("AcDwc3Xhci: %s quiesced legacy xHCI (cmd 0x%x->0x%x sts 0x%x->0x%x)\n", provider->getName (), usbcmd,
               regRead32 (base, capLen + 0x00u), usbsts, regRead32 (base, capLen + 0x04u));
      }
    }
  }

  map->release ();
}

void
AcDwc3Xhci::prepareDwc3HostMode (IOService *provider)
{
  uint32_t dwc3Init = 0;
  if (!ReadPropU32 (provider, "dwc3-init", dwc3Init) || (dwc3Init == 0u)) {
    return;
  }

  uint32_t usbIdx = 0;
  bool     hasIdx = ReadPropU32 (provider, "qcom-usb-index", usbIdx);
  uint32_t hsPhys = (hasIdx && (usbIdx == 2u)) ? 4u : 1u;
  uint32_t ssPhys = (hasIdx && (usbIdx == 2u)) ? 2u : 1u;
  (void)ReadPropU32 (provider, "dwc3-hs-phys", hsPhys);
  (void)ReadPropU32 (provider, "dwc3-ss-phys", ssPhys);
  if ((hsPhys == 0u) || (hsPhys > 8u)) {
    hsPhys = 1u;
  }
  if ((ssPhys == 0u) || (ssPhys > 8u)) {
    ssPhys = 1u;
  }

  IOMemoryMap *map = provider->mapDeviceMemoryWithIndex (0);
  if (map == nullptr) {
    IOLog ("AcDwc3Xhci: failed to map MMIO for DWC3 pre-init\n");
    return;
  }

  if (map->getLength () >= 0xC640u) {
    uint64_t base = (uint64_t)map->getVirtualAddress ();
    uint32_t snps = regRead32 (base, kDwc3GsnpsidOff);
    uint32_t gctl = regRead32 (base, kDwc3GctlOff);
    uint32_t gsts = regRead32 (base, kDwc3GstsOff);
    uint32_t cap0 = regRead32 (base, 0x0000u);
    uint32_t hcs1 = regRead32 (base, 0x0004u);

    IOLog ("AcDwc3Xhci: %s DWC3 snps=0x%08x gctl=0x%08x gsts=0x%08x cap=0x%08x hcs1=0x%08x\n", provider->getName (),
           snps, gctl, gsts, cap0, hcs1);

    // Prepare HS and SS PHY control bits prior to PHY initialization: clear UX_EXIT_PX
    // (bit 27), SUSPHY, and PHYSOFTRST, and keep ENBLSLPM enabled on platform-managed HS PHYs.
    bool isQcomManaged = (hasIdx && (usbIdx < 3u));

    if (!isQcomManaged) {
      uint32_t newGctl = (gctl & ~(kDwc3GctlPrtCapMask | kDwc3GctlCoreRst)) | kDwc3GctlPrtCapHost | kDwc3GctlDsblClkGt;
      if (newGctl != gctl) {
        regWrite32 (base, kDwc3GctlOff, newGctl);
        IODelay (100);
        IOLog ("AcDwc3Xhci: %s updated GCTL 0x%08x -> 0x%08x\n", provider->getName (), gctl,
               regRead32 (base, kDwc3GctlOff));
      }
    }

    uint32_t hsChanged = 0u;
    for (uint32_t i = 0; i < hsPhys; i++) {
      uint32_t off     = kDwc3Gusb2PhyCfg0 + i * 4u;
      uint32_t phy2    = regRead32 (base, off);
      uint32_t newPhy2 = isQcomManaged ? ((phy2 & ~(kDwc3Gusb2Susphy | kDwc3Gusb2PhyRst)) | kDwc3Gusb2EnblSlpm)
                                       : (phy2 & ~(kDwc3Gusb2Susphy | kDwc3Gusb2EnblSlpm | kDwc3Gusb2PhyRst));
      if (newPhy2 != phy2) {
        regWrite32 (base, off, newPhy2);
        hsChanged++;
      }
    }
    uint32_t ssChanged = 0u;
    for (uint32_t i = 0; i < ssPhys; i++) {
      uint32_t off     = kDwc3Gusb3PipeCtl0 + i * 4u;
      uint32_t phy3    = regRead32 (base, off);
      uint32_t newPhy3 = phy3 & ~(kDwc3Gusb3Susphy | kDwc3Gusb3UxExitPx | kDwc3Gusb3PhyRst);
      if (newPhy3 != phy3) {
        regWrite32 (base, off, newPhy3);
        ssChanged++;
      }
    }
    IOLog ("AcDwc3Xhci: %s pre-phy hs=%u(upd=%u) ss=%u(upd=%u) phy2[0]=0x%08x phy3[0]=0x%08x\n", provider->getName (),
           hsPhys, hsChanged, ssPhys, ssChanged, regRead32 (base, kDwc3Gusb2PhyCfg0),
           regRead32 (base, kDwc3Gusb3PipeCtl0));
  }

  map->release ();
}

void
AcDwc3Xhci::finishDwc3PostPhy (IOService *provider)
{
  uint32_t usbIdx = 0;
  if (!ReadPropU32 (provider, "qcom-usb-index", usbIdx) || (usbIdx >= 3u)) {
    return;
  }

  uint32_t hsPhys = (usbIdx == 2u) ? 4u : 1u;
  uint32_t ssPhys = (usbIdx == 2u) ? 2u : 1u;
  (void)ReadPropU32 (provider, "dwc3-hs-phys", hsPhys);
  (void)ReadPropU32 (provider, "dwc3-ss-phys", ssPhys);
  if ((hsPhys == 0u) || (hsPhys > 8u)) {
    hsPhys = 1u;
  }
  if ((ssPhys == 0u) || (ssPhys > 8u)) {
    ssPhys = 1u;
  }

  IOMemoryMap *map = provider->mapDeviceMemoryWithIndex (0);
  if (map == nullptr) {
    return;
  }

  if (map->getLength () >= 0xC640u) {
    uint64_t base = (uint64_t)map->getVirtualAddress ();

    // Enable SUSPHY across all HS and SS PHYs after PHY initialization.
    for (uint32_t i = 0; i < hsPhys; i++) {
      uint32_t off  = kDwc3Gusb2PhyCfg0 + i * 4u;
      uint32_t phy2 = regRead32 (base, off) | kDwc3Gusb2Susphy;
      regWrite32 (base, off, phy2);
    }
    for (uint32_t i = 0; i < ssPhys; i++) {
      uint32_t off  = kDwc3Gusb3PipeCtl0 + i * 4u;
      uint32_t phy3 = (regRead32 (base, off) & ~kDwc3Gusb3UxExitPx) | kDwc3Gusb3Susphy;
      regWrite32 (base, off, phy3);
    }

    // Configure DWC3 global control for host mode: set PRTCAPDIR=Host and clear
    // CORESOFTRESET, SCALEDOWN, DISSCRAMBLE, and DSBLCLKGTNG.
    uint32_t gctl = regRead32 (base, kDwc3GctlOff);
    gctl &= ~(kDwc3GctlPrtCapMask | kDwc3GctlCoreRst | kDwc3GctlScaleMask | kDwc3GctlDisScram | kDwc3GctlDsblClkGt);
    gctl |= kDwc3GctlPrtCapHost;
    if ((gctl & kDwc3GctlPwrDnMask) == 0u) {
      gctl |= kDwc3GctlPwrDnScale2;
    }
    regWrite32 (base, kDwc3GctlOff, gctl);
    IODelay (100);

    IOLog ("AcDwc3Xhci: %s post-phy gctl=0x%08x phy2=0x%08x phy3=0x%08x guctl=0x%08x fladj=0x%08x\n",
           provider->getName (), regRead32 (base, kDwc3GctlOff), regRead32 (base, kDwc3Gusb2PhyCfg0),
           regRead32 (base, kDwc3Gusb3PipeCtl0), regRead32 (base, kDwc3GuctlOff), regRead32 (base, kDwc3GfladjOff));
  }

  map->release ();
}

bool
AcDwc3Xhci::start (IOService *provider)
{
  IOLog ("AcDwc3Xhci: start(%s)\n", provider ? provider->getName () : "(null)");
  if (provider == nullptr) {
    return false;
  }

  if (!prepareQcomClocks (provider)) {
    IOLog ("AcDwc3Xhci: %s clock init failed (continuing)\n", provider->getName ());
  }

  EnablePciEcamIfConfigured (provider);
  quiesceLegacyXhci (provider);
  resetQcomDwc3Bcr (provider);

  if (!prepareArmSmmu (provider)) {
    IOLog ("AcDwc3Xhci: %s SMMU bind failed\n", provider->getName ());
    return false;
  }

  prepareDwc3HostMode (provider);
  prepareQcomPhys (provider);
  finishDwc3PostPhy (provider);

  // Sanity-check xHCI MMIO before handing to AppleUSBXHCI (guards against 0xFFFFFFFF / unpowered MMIO)
  if (IOMemoryMap *chkMap = provider->mapDeviceMemoryWithIndex (0)) {
    uint64_t va   = (uint64_t)chkMap->getVirtualAddress ();
    uint64_t pa   = (uint64_t)chkMap->getPhysicalAddress ();
    uint32_t cap0 = regRead32 (va, 0x00u);
    uint32_t hcs1 = regRead32 (va, 0x04u);
    uint32_t hcs2 = regRead32 (va, 0x08u);
    uint32_t hcc1 = regRead32 (va, 0x10u);
    uint32_t rts  = regRead32 (va, 0x18u) & ~0x1Fu;
    IOLog ("AcDwc3Xhci: %s pa=0x%llx len=0x%llx cap0=0x%08x hcs1=0x%08x hcs2=0x%08x hcc1=0x%08x\n",
           provider->getName (), (unsigned long long)pa, (unsigned long long)chkMap->getLength (), cap0, hcs1, hcs2,
           hcc1);
    chkMap->release ();
    if ((cap0 == 0xFFFFFFFFu) || (cap0 == 0u)) {
      IOLog ("AcDwc3Xhci: %s invalid xHCI CAPLENGTH/HCIVERSION (0x%08x), aborting start\n", provider->getName (), cap0);
      return false;
    }
    mPreCapLen   = cap0 & 0xFFu;
    mPreMaxIntrs = (hcs1 >> 8) & 0x7FFu;
    mPreRtsOff   = rts;
  }

  // Configure AppleUSBHostController for non-coherent ARM64 DMA when requested:
  //   +1312 (0x520): IODMACommand::MappingOptions = kUnmapped (AcNonCoherentDMACommand handles DMA)
  //   +1316 (0x524): DMA alignment = 1
  //   +1320 (0x528): minAlignment = 1
  //   +1324 (0x52C): controller ring/context buffer options = kIODirectionInOut | kIOMapWriteCombineCache (Normal-NC)
  //   +1328 (0x530): createIOBuffer default options = kIOMapDefaultCache (0, WB-WA cached)
  uint32_t nonCoherent = 0;
  if (ReadPropU32 (provider, "non-coherent", nonCoherent) && (nonCoherent != 0u)) {
    mNonCoherent                = true;
    uint8_t *base               = (uint8_t *)this;
    *(uint32_t *)(base + 1312u) = (uint32_t)IODMACommand::kUnmapped;
    *(uint32_t *)(base + 1316u) = 1u;
    *(uint32_t *)(base + 1320u) = 1u;
    *(uint32_t *)(base + 1324u) = (uint32_t)(kIODirectionInOut | kIOMapWriteCombineCache);
    *(uint32_t *)(base + 1328u) = (uint32_t)kIOMapDefaultCache;
    IOLog ("AcDwc3Xhci: %s enabled AcNonCoherentDMACommand (WB-WA ioBuf + direct dc civac >=4K + 64K NC bounce)\n",
           provider->getName ());
  }

  bool ok = AppleUSBXHCI::start (provider);
  IOLog ("AcDwc3Xhci: AppleUSBXHCI::start(%s) -> %s\n", provider->getName (), ok ? "OK" : "FAILED");
  if (ok) {
    startIrqFallbackTimer (provider);
    if (IOMemoryMap *postMap = provider->mapDeviceMemoryWithIndex (0)) {
      uint64_t va     = (uint64_t)postMap->getVirtualAddress ();
      uint32_t capLen = regRead32 (va, 0x00u) & 0xFFu;
      uint32_t hcs1   = regRead32 (va, 0x04u);
      uint32_t usbcmd = regRead32 (va, capLen + 0x00u);
      uint32_t usbsts = regRead32 (va, capLen + 0x04u);
      uint32_t maxP   = (hcs1 >> 24) & 0xFFu;
      uint32_t psc[6] = {0, 0, 0, 0, 0, 0};
      for (uint32_t p = 0; (p < maxP) && (p < 6u); p++) {
        psc[p] = regRead32 (va, capLen + 0x400u + p * 0x10u);
      }
      if (maxP > 2u) {
        IOLog ("AcDwc3Xhci: %s post-start cmd=0x%08x sts=0x%08x ports=%u psc=0x%x,0x%x,0x%x,0x%x,0x%x,0x%x\n",
               provider->getName (), usbcmd, usbsts, maxP, psc[0], psc[1], psc[2], psc[3], psc[4], psc[5]);
      } else {
        IOLog ("AcDwc3Xhci: %s post-start cmd=0x%08x sts=0x%08x ports=%u psc1=0x%08x psc2=0x%08x\n",
               provider->getName (), usbcmd, usbsts, maxP, psc[0], psc[1]);
      }
      postMap->release ();
    }
  }
  return ok;
}
