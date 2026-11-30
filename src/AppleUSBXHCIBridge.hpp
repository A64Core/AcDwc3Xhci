/*
 * Copyright (c) 2026, A64Core Contributors. All rights reserved.
 * SPDX-License-Identifier: BSD-3-Clause
 */

#pragma once

#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOService.h>
#include <kern/thread_call.h>

class IODMACommand;
class IOFilterInterruptEventSource;
class IOInterruptEventSource;
class IOMapper;
class IOUSBHostDevice;
class IOUSBHostInterface;
class IOUSBHostStream;

class IOUSBHostPipe : public OSObject {
public:
  struct StandardUSBDescriptors;
};

namespace StandardUSB {
struct HubDescriptor;
struct SuperSpeedHubDescriptor;
struct EndpointDescriptor;
struct ConfigurationDescriptor;
} // namespace StandardUSB

class AppleUSBHostPort;
class AppleUSBHostRequest;
class AppleUSBXHCIDevice;
class AppleUSBXHCIEndpoint;
class AppleUSBXHCIInterrupter;
class AppleUSBXHCIRequestPool;
class AppleUSBXHCIIsochronousRequestPool;
class AppleUSBXHCITDPool;
class AppleUSBXHCICommandRing;
class AppleUSBXHCITransferRing;
class AppleUSBXHCIIsochronousTransferRing;

enum tInternalUSBHostConnectionSpeed : uint32_t {};
enum tRegisterHubFlags : uint32_t {};
enum tAppleUSBHostControllerFilterRequest : uint32_t {};
enum tUSBLinkState : uint32_t {};
enum tUSBLPMExitLatency : uint32_t {};

namespace StandardUSBXHCI {
struct StandardUSBXHCIProtocolCapability;
struct StandardUSBXHCITRB;
enum tXHCITestMode : uint32_t {};
} // namespace StandardUSBXHCI

class AppleUSBHostController : public IOService {
OSDeclareAbstractStructors (AppleUSBHostController)

  public : struct tControllerDidTerminateArguments;
  struct CreatePipeArgs;

  // IOService overrides matching AppleUSBHostController vtable
  virtual bool          init (OSDictionary *properties = nullptr) override;
  virtual void          free () override;
  virtual IOReturn      setProperties (OSObject *properties) override;
  virtual bool          didTerminate (IOService *provider, IOOptionBits options, bool *defer) override;
  virtual void          systemWillShutdown (IOOptionBits specifier) override;
  virtual void          registerService (IOOptionBits options = 0) override;
  virtual bool          start (IOService *provider) override;
  virtual void          stop (IOService *provider) override;
  virtual bool          open (IOService *forClient, IOOptionBits options = 0, void *arg = nullptr) override;
  virtual void          close (IOService *forClient, IOOptionBits options = 0) override;
  virtual bool          handleOpen (IOService *forClient, IOOptionBits options, void *arg) override;
  virtual void          handleClose (IOService *forClient, IOOptionBits options) override;
  virtual bool          handleIsOpen (const IOService *forClient) const override;
  virtual bool          terminate (IOOptionBits options = 0) override;
  virtual bool          matchPropertyTable (OSDictionary *table, SInt32 *score) override;
  virtual bool          attach (IOService *provider) override;
  virtual IOWorkLoop   *getWorkLoop () const override;
  virtual IOReturn      message (UInt32 type, IOService *provider, void *argument = nullptr) override;
  virtual void          PMstop () override;
  virtual IOReturn      setPowerState (unsigned long powerStateOrdinal, IOService *whatDevice) override;
  virtual unsigned long maxCapabilityForDomainState (IOPMPowerFlags domainState) override;
  virtual unsigned long initialPowerStateForDomainState (IOPMPowerFlags domainState) override;
  virtual IOReturn      powerStateWillChangeTo (IOPMPowerFlags capabilities, unsigned long stateNumber,
                                                IOService *whatDevice) override;
  virtual IOReturn      powerStateDidChangeTo (IOPMPowerFlags capabilities, unsigned long stateNumber,
                                               IOService *whatDevice) override;

  // Slots 274..377 matching IOUSBHostFamily ABI
  virtual uint64_t         getSystemWakeTime ();
  virtual bool             openGated (IOService *forClient, unsigned int options, void *arg);
  virtual void             closeGated (IOService *forClient, unsigned int options);
  virtual bool             controllerRegistered (void *target, IOService *newService, IONotifier *notifier);
  virtual void             controllerRegisteredThreadCall (thread_call_t threadCall);
  virtual void             didTerminateThreadCall (tControllerDidTerminateArguments *args);
  virtual void             didTerminateThreadCallGated (IOService *provider, unsigned int options);
  virtual void             stopThreadCall (thread_call_t threadCall);
  virtual void             stopThreadCallCompleteGated ();
  virtual void             stopThreadCallGated ();
  virtual IOReturn         forcePower (unsigned long state, unsigned int flags);
  virtual uint32_t         getHardwareState () const;
  virtual IOReturn         setPowerStateGated (unsigned long state, IOService *whatDevice);
  virtual IOReturn         powerStateDidChangeToGated (unsigned long capabilities, unsigned long state, IOService *dev);
  virtual IOReturn         lowerOnePowerStateTo (unsigned long state);
  virtual IOReturn         raiseOnePowerStateTo (unsigned long state);
  virtual IOReturn         forcePowerGated (unsigned long state, unsigned int flags);
  virtual void             pmStopThreadCall (thread_call_t threadCall);
  virtual IOReturn         setPowerFloor (unsigned long state);
  virtual IOReturn         setPowerFloorGated (unsigned long state);
  virtual unsigned long    defaultPowerState () const;
  virtual unsigned long    maxPowerState () const;
  virtual void             applyAllTunables ();
  virtual IOReturn         applyTunablesData (IOMemoryDescriptor *desc, OSData *data) const;
  virtual bool             tryAddressLock ();
  virtual void             releaseAddressLock ();
  virtual IOReturn         createDevice (tInternalUSBHostConnectionSpeed speed, unsigned int port, unsigned int route);
  virtual IOReturn         destroyDevice (IOUSBHostDevice *device);
  virtual IOUSBHostDevice *createIOUSBHostDevice (tInternalUSBHostConnectionSpeed speed, unsigned short addr,
                                                  unsigned int port);
  virtual IOReturn         registerHub (IOUSBHostDevice *device, StandardUSB::HubDescriptor const *desc,
                                        tRegisterHubFlags flags);
  virtual IOReturn         registerHub (IOUSBHostDevice *device, StandardUSB::SuperSpeedHubDescriptor const *desc);
  virtual IOReturn         unregisterHub (IOUSBHostDevice *device);
  virtual IOReturn         registerHubGated (IOUSBHostDevice *device, StandardUSB::HubDescriptor const *desc,
                                             tRegisterHubFlags flags);
  virtual IOReturn         registerSuperSpeedHubGated (IOUSBHostDevice                            *device,
                                                       StandardUSB::SuperSpeedHubDescriptor const *desc);
  virtual IOReturn         unregisterHubGated (IOUSBHostDevice *device);
  virtual IOUSBHostPipe   *createPipe (StandardUSB::EndpointDescriptor const      *ep,
                                       StandardUSB::ConfigurationDescriptor const *cfg, IOUSBHostDevice *dev,
                                       IOUSBHostInterface *intf);
  virtual IOReturn         io (AppleUSBHostRequest *request);
  virtual IOReturn         abortPipe (IOUSBHostPipe *pipe, int options, IOService *client);
  virtual IOReturn         clearPipeStall (IOUSBHostPipe *pipe);
  virtual IOReturn         suspendPipes (IOUSBHostDevice *device);
  virtual IOReturn         resumePipes (IOUSBHostDevice *device);
  virtual IOReturn         adjustPipe (IOUSBHostPipe *pipe, IOUSBHostPipe::StandardUSBDescriptors &descs);
  virtual IOReturn         closePipe (IOUSBHostPipe *pipe);
  virtual IOReturn         enableStreams (IOUSBHostPipe *pipe);
  virtual IOReturn         disableStreams (IOUSBHostPipe *pipe);
  virtual IOUSBHostStream *createStream (IOUSBHostDevice *dev, IOUSBHostPipe *pipe, unsigned int streamID);
  virtual IOReturn         abortStream (IOUSBHostStream *stream, int options);
  virtual IOReturn         closeStream (IOUSBHostStream *stream);
  virtual IOReturn         enablePacketFilter (void (*fn1) (AppleUSBHostController *, AppleUSBHostRequest *),
                                               void (*fn2) (AppleUSBHostController *, AppleUSBHostRequest *));
  virtual IOReturn         disablePacketFilter ();
  virtual IOReturn filterPacket (AppleUSBHostRequest *request, int status, tAppleUSBHostControllerFilterRequest type);
  virtual IOReturn createPipeGated (CreatePipeArgs *args, IOUSBHostPipe *&pipe);
  virtual IOReturn ioGated (AppleUSBHostRequest *request);
  virtual IOReturn abortPipeGated (IOUSBHostPipe *pipe, int options, IOService *client);
  virtual IOReturn clearPipeStallGated (IOUSBHostPipe *pipe);
  virtual IOReturn suspendPipesGated (IOUSBHostDevice *device);
  virtual IOReturn resumePipesGated (IOUSBHostDevice *device);
  virtual IOReturn adjustPipeGated (IOUSBHostPipe *pipe, IOUSBHostPipe::StandardUSBDescriptors &descs);
  virtual IOReturn closePipeGated (IOUSBHostPipe *pipe);
  virtual IOReturn enableStreamsGated (IOUSBHostPipe *pipe);
  virtual IOReturn disableStreamsGated (IOUSBHostPipe *pipe);
  virtual IOReturn createStreamGated (IOUSBHostDevice *dev, IOUSBHostPipe *pipe, unsigned int streamID,
                                      IOUSBHostStream *&stream);
  virtual IOReturn abortStreamGated (IOUSBHostStream *stream, int options);
  virtual IOReturn closeStreamGated (IOUSBHostStream *stream);
  virtual IOMemoryDescriptor     *createIOBuffer (unsigned int options, unsigned long long capacity);
  virtual IODMACommand           *getDMACommand (unsigned int options, unsigned int alignment);
  virtual void                    returnDMACommand (IODMACommand *cmd);
  virtual IOReturn                currentMicroframe (unsigned long long &frame, unsigned long long &time);
  virtual IOReturn                referenceMicroframe (unsigned long long &frame, unsigned long long &time);
  virtual AppleUSBHostPort       *getCompanionPort (AppleUSBHostPort *port, unsigned int speed);
  virtual AppleUSBHostController *getCompanionController (unsigned int loc, unsigned char speed);
  virtual IOReturn allocateDownstreamBusCurrent (IOService *client, unsigned int &wake, unsigned int &sleep);
  virtual IOReturn getLPMExitLatency (unsigned int port, tUSBLinkState state, tUSBLPMExitLatency type,
                                      unsigned int &latency);
  virtual IOReturn adjustDeviceMaxExitLatency (IOUSBHostDevice *dev, unsigned int latency);
  virtual IOReturn setMaximumPortLinkSpeed (unsigned int port, tInternalUSBHostConnectionSpeed speed);
  virtual uint32_t getBusNumber () const;
  virtual IOReturn getCompanionControllerGated (unsigned int loc, unsigned char speed, AppleUSBHostController *&ctrl);
  virtual IOReturn allocateDownstreamBusCurrentGated (IOService *client, unsigned int &wake, unsigned int &sleep,
                                                      int &ret);
  virtual IOReturn getLPMExitLatencyGated (unsigned int port, tUSBLinkState state, tUSBLPMExitLatency type,
                                           unsigned int &latency);
  virtual IOReturn adjustDeviceMaxExitLatencyGated (IOUSBHostDevice *dev, unsigned int latency);
  virtual IOReturn generateBusNumber (unsigned char &busNum);
  virtual IOReturn createPorts ();
  virtual bool     filterOccurred (IOFilterInterruptEventSource *source);
  virtual void     interruptOccurred (IOInterruptEventSource *source, int count);
  virtual void     hardwareException (unsigned int flags);
  virtual void     hardwareExceptionThreadCall (unsigned int flags);
  virtual void     hardwareExceptionThreadCallGated (unsigned int flags);
  virtual const char *stringFromHardwareException (unsigned int flags);
  virtual IOMapper   *copyMapper ();
  virtual IOReturn    addMapperReference (bool enable);
  virtual IOReturn    removeMapperReference ();
  virtual IOReturn    enableMapper ();
  virtual IOReturn    disableMapper ();
  virtual IOReturn    addClockReference ();
  virtual IOReturn    removeClockReference ();
  virtual IOReturn    enableClock ();
  virtual IOReturn    disableClock ();
  virtual bool        serializeStatistics (void *ref, OSSerialize *s);
  virtual bool        serializeStatisticsGated (OSDictionary *dict, OSSerialize *s);
  virtual void        updatePowerStatistics ();
  virtual uint64_t    getRawMicroFrameCount ();
  virtual uint64_t    makeMicroframeNumber (unsigned long long a, unsigned long long b) const;
  virtual IOReturn    generateRawReferenceMicroframe (unsigned long long &frame);
  virtual uint32_t    getNvramOptions ();

protected:
  uint8_t _hostControllerPad[0x580 - sizeof (IOService)];
};

static_assert (sizeof (AppleUSBHostController) == 0x580, "AppleUSBHostController size mismatch");

class AppleUSBXHCI : public AppleUSBHostController {
OSDeclareAbstractStructors (AppleUSBXHCI)

  public : enum tCapability : uint32_t {};
  enum XHCIPeriodicBandwidthUsage : uint32_t {};

  // Inherited overrides provided by AppleUSBXHCI
  virtual bool     init (OSDictionary *properties = nullptr) override;
  virtual void     free () override;
  virtual bool     start (IOService *provider) override;
  virtual void     stopThreadCallGated () override;
  virtual IOReturn setPowerStateGated (unsigned long state, IOService *whatDevice) override;
  virtual IOReturn lowerOnePowerStateTo (unsigned long state) override;
  virtual IOReturn raiseOnePowerStateTo (unsigned long state) override;
  virtual IOReturn createDevice (tInternalUSBHostConnectionSpeed speed, unsigned int port, unsigned int route) override;
  virtual IOReturn destroyDevice (IOUSBHostDevice *device) override;
  virtual IOReturn registerHubGated (IOUSBHostDevice *device, StandardUSB::HubDescriptor const *desc,
                                     tRegisterHubFlags flags) override;
  virtual IOReturn registerSuperSpeedHubGated (IOUSBHostDevice                            *device,
                                               StandardUSB::SuperSpeedHubDescriptor const *desc) override;
  virtual IOReturn io (AppleUSBHostRequest *request) override;
  virtual IOReturn createPipeGated (CreatePipeArgs *args, IOUSBHostPipe *&pipe) override;
  virtual IOReturn ioGated (AppleUSBHostRequest *request) override;
  virtual IOReturn abortPipeGated (IOUSBHostPipe *pipe, int options, IOService *client) override;
  virtual IOReturn clearPipeStallGated (IOUSBHostPipe *pipe) override;
  virtual IOReturn suspendPipesGated (IOUSBHostDevice *device) override;
  virtual IOReturn resumePipesGated (IOUSBHostDevice *device) override;
  virtual IOReturn adjustPipeGated (IOUSBHostPipe *pipe, IOUSBHostPipe::StandardUSBDescriptors &descs) override;
  virtual IOReturn closePipeGated (IOUSBHostPipe *pipe) override;
  virtual IOReturn enableStreamsGated (IOUSBHostPipe *pipe) override;
  virtual IOReturn disableStreamsGated (IOUSBHostPipe *pipe) override;
  virtual IOReturn createStreamGated (IOUSBHostDevice *dev, IOUSBHostPipe *pipe, unsigned int streamID,
                                      IOUSBHostStream *&stream) override;
  virtual IOReturn abortStreamGated (IOUSBHostStream *stream, int options) override;
  virtual IOReturn closeStreamGated (IOUSBHostStream *stream) override;
  virtual IOMemoryDescriptor *createIOBuffer (unsigned int options, unsigned long long capacity) override;
  virtual IODMACommand       *getDMACommand (unsigned int options, unsigned int alignment) override;
  virtual void                returnDMACommand (IODMACommand *cmd) override;
  virtual AppleUSBHostPort   *getCompanionPort (AppleUSBHostPort *port, unsigned int speed) override;
  virtual IOReturn            getLPMExitLatencyGated (unsigned int port, tUSBLinkState state, tUSBLPMExitLatency type,
                                                      unsigned int &latency) override;
  virtual IOReturn            adjustDeviceMaxExitLatencyGated (IOUSBHostDevice *dev, unsigned int latency) override;
  virtual IOReturn            createPorts () override;
  virtual bool                filterOccurred (IOFilterInterruptEventSource *source) override;
  virtual void                interruptOccurred (IOInterruptEventSource *source, int count) override;
  virtual void                hardwareException (unsigned int flags) override;
  virtual void                hardwareExceptionThreadCall (unsigned int flags) override;
  virtual const char         *stringFromHardwareException (unsigned int flags) override;
  virtual uint64_t            getRawMicroFrameCount () override;
  virtual uint64_t            makeMicroframeNumber (unsigned long long a, unsigned long long b) const override;
  virtual IOReturn            generateRawReferenceMicroframe (unsigned long long &frame) override;

  // Slots 378..421 introduced by AppleUSBXHCI
  virtual IOReturn          testMode (unsigned int port, StandardUSBXHCI::tXHCITestMode mode);
  virtual bool              hasCapability (tCapability cap);
  virtual uint32_t          getSlotForDevice (IOUSBHostDevice *device);
  virtual uint32_t          getSlotForDevice (AppleUSBXHCIDevice *device);
  virtual IOReturn          getCompanionPortGated (AppleUSBHostPort *port, unsigned int speed, AppleUSBHostPort *&comp);
  virtual bool              isochronousFilterInterrupt (IOFilterInterruptEventSource *source);
  virtual void              isochronousInterrupt (IOInterruptEventSource *source, int count);
  virtual bool              ioFilterInterrupt (IOFilterInterruptEventSource *source);
  virtual void              ioInterrupt (IOInterruptEventSource *source, int count);
  virtual bool              primaryFilterInterrupt (IOFilterInterruptEventSource *source);
  virtual void              primaryInterrupt (IOInterruptEventSource *source, int count);
  virtual void              portInterrupt (StandardUSBXHCI::StandardUSBXHCITRB const *trb);
  virtual void              manuallyProcessInterrupts ();
  virtual void              ringDoorbell (unsigned int slot, unsigned int target);
  virtual AppleUSBHostPort *createPort (StandardUSBXHCI::StandardUSBXHCIProtocolCapability *cap, unsigned int idx,
                                        unsigned int type);
  virtual IOReturn          reset ();
  virtual IOReturn          saveState ();
  virtual IOReturn          restoreState ();
  virtual IOReturn          cacheCapabilityRegisters ();
  virtual void             *getNextCapability (void *current);
  virtual void             *getNextLegacyCapability (void *current);
  virtual void             *getNextProtocolCapability (void *current);
  virtual AppleUSBXHCIDevice                  *createInternalDevice (unsigned int slot);
  virtual AppleUSBXHCIEndpoint                *createInternalEndpoint (AppleUSBXHCIDevice                         *dev,
                                                                       StandardUSB::EndpointDescriptor const      *ep,
                                                                       StandardUSB::ConfigurationDescriptor const *cfg);
  virtual AppleUSBXHCITransferRing            *createTransferRing (AppleUSBXHCIEndpoint *ep, unsigned int streamID);
  virtual AppleUSBXHCIIsochronousTransferRing *createIsochronousTransferRing (AppleUSBXHCIEndpoint *ep);
  virtual AppleUSBXHCITDPool                  *createTDPool ();
  virtual AppleUSBXHCICommandRing             *createCommandRing (AppleUSBXHCIInterrupter *intr, unsigned int size,
                                                                  IOMapper *mapper);
  virtual AppleUSBXHCIRequestPool             *createRequestPool ();
  virtual AppleUSBXHCIIsochronousRequestPool  *createIsochronousRequestPool ();
  virtual IOReturn                             registerPeriodicTransferRing (AppleUSBXHCITransferRing *ring);
  virtual IOReturn                             unregisterPeriodicTransferRing (AppleUSBXHCITransferRing *ring);
  virtual XHCIPeriodicBandwidthUsage           getPeriodicBandwidthUsage ();
  virtual void                                 updateSystemPowerManagement (XHCIPeriodicBandwidthUsage usage);
  virtual uint16_t                             regRead16 (unsigned long long base, unsigned int offset);
  virtual uint32_t                             regRead32 (unsigned long long base, unsigned int offset);
  virtual uint64_t                             regRead64 (unsigned long long base, unsigned int offset);
  virtual void regWrite32 (unsigned long long base, unsigned int offset, unsigned int value);
  virtual void regWrite64 (unsigned long long base, unsigned int offset, unsigned long long value);
  virtual void regOr32 (unsigned long long base, unsigned int offset, unsigned int value);
  virtual void regOr64 (unsigned long long base, unsigned int offset, unsigned long long value);
  virtual void regAnd32 (unsigned long long base, unsigned int offset, unsigned int value);
  virtual void regAnd64 (unsigned long long base, unsigned int offset, unsigned long long value);
  virtual void executePendingCommands (AppleUSBXHCIDevice *device);

protected:
  uint8_t _xhciPad[0xF20 - 0x580];
};

static_assert (sizeof (AppleUSBXHCI) == 0xF20, "AppleUSBXHCI size mismatch");
