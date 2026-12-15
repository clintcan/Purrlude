#pragma once

#include "BleMidiLink_linux.h"
#include "BleMidiService.h"

namespace purrlude
{

/** What the Linux backend talks to. The defaults are the real thing; tests use a stand-in BlueZ
    on a private bus, and a stand-in device.
*/
struct LinuxBleMidiOptions
{
    struct Address { juce::String adapter, device; bool adapterIsRandom = false, deviceIsRandom = false, paired = false; };

    juce::String busAddress;                            ///< Empty for the system bus
    std::function<int (const Address&)> openSocket;     ///< Null for openAttSocket. A socket, or -1 with errno set
    std::function<std::unique_ptr<BleMidiPort> (const juce::String& deviceName)> makePort;   ///< Null for createAlsaBleMidiPort
    int settleMs = 5000;                                ///< Between BlueZ letting a device go and connecting to it
};

std::unique_ptr<BleMidiService> createLinuxBleMidiService (LinuxBleMidiOptions = {});

} // namespace purrlude
