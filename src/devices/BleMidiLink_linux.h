#pragma once

#include <juce_audio_basics/juce_audio_basics.h>

#include <atomic>
#include <functional>
#include <memory>
#include <thread>
#include <vector>

namespace purrlude
{

/** Where a connected device's MIDI goes to and comes from on the computer's side. Used on the
    link's thread only.
*/
class BleMidiPort
{
public:
    virtual ~BleMidiPort() = default;

    /** A message from the device. */
    virtual void write (const juce::MidiMessage&) = 0;

    /** Readable when read() has messages for the device. -1 if it never does. */
    virtual int getFileDescriptor() const = 0;
    virtual std::vector<juce::MidiMessage> read() = 0;
};

/** An ALSA sequencer client named after the device with one port, "<name> Bluetooth", for any
    program to read and write: what BlueZ's own MIDI profile makes. Null if ALSA has no sequencer.
*/
std::unique_ptr<BleMidiPort> createAlsaBleMidiPort (const juce::String& deviceName);

/** A socket connecting (without blocking) to a Bluetooth LE device's ATT channel, or -1 with
    errno set. secure asks for encryption, with the keys of the device's pairing.
*/
int openAttSocket (const juce::String& adapterAddress, bool adapterIsRandom,
                   const juce::String& deviceAddress, bool deviceIsRandom, bool secure);

/** A connection to a Bluetooth LE MIDI device: a small ATT client on a socket of its own, not
    bluetoothd's.

    BlueZ's GATT client can't read every device. A Roland GO:KEYS 5 gives its characteristics'
    types wrongly where they're listed as attributes (Find Information says fff2 for the MIDI I/O
    characteristic), though their declarations are right; BlueZ 5.72 then loses the characteristic,
    and its MIDI profile makes a port that stays silent. This goes by the declarations.

    Everything happens on the link's thread, the callbacks too.
*/
class BleMidiLink
{
public:
    struct Callbacks
    {
        std::function<std::unique_ptr<BleMidiPort>()> makePort;     ///< Called once the device is ready
        std::function<void()> onReady;
        std::function<void (const juce::String& reason, int error)> onClosed;   ///< Once, unless deleted first. error is an errno, or 0
    };

    /** Takes over the socket, which may still be connecting. */
    BleMidiLink (int socket, Callbacks);

    /** Closes the connection. No callbacks come after this returns. */
    ~BleMidiLink();

private:
    struct Closed { juce::String reason; int error = 0; };
    using Bytes = std::vector<uint8_t>;

    void run();
    void waitForConnection();
    void setUp();
    void exchangeMidi (BleMidiPort&);
    void findMidiCharacteristic();
    uint16_t findConfiguration (uint16_t first, uint16_t last);

    bool wait (int extraDescriptor, short socketEvents, int timeoutMs);
    void send (const Bytes&);
    Bytes receive();                    ///< Empty if it was dealt with, or there's nothing
    Bytes request (const Bytes&);       ///< The answer, an error's too

    int socket = -1, wake = -1;
    Callbacks callbacks;
    std::atomic<bool> stopping { false };

    int mtu = 23;
    uint16_t valueHandle = 0, characteristicEnd = 0;
    uint8_t properties = 0;
    std::function<void (const uint8_t*, size_t)> onPacket;

    std::thread thread;

    JUCE_DECLARE_NON_COPYABLE (BleMidiLink)
};

} // namespace purrlude
