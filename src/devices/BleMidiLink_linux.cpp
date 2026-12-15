#include "BleMidiLink_linux.h"
#include "BleMidiPacket.h"

#include <alsa/asoundlib.h>

#include <array>
#include <cerrno>
#include <cstring>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <unistd.h>

namespace purrlude
{

namespace
{
    // The UUIDs as they're sent, lowest byte first.
    constexpr std::array<uint8_t, 16> midiService        { 0x00, 0xc7, 0xc4, 0x4e, 0xe3, 0x6c, 0x51, 0xa7, 0x33, 0x4b, 0xe8, 0xed, 0x5a, 0x0e, 0xb8, 0x03 };
    constexpr std::array<uint8_t, 16> midiCharacteristic { 0xf3, 0x6b, 0x10, 0x9d, 0x66, 0xf2, 0xa9, 0xa1, 0x12, 0x41, 0x68, 0x38, 0xdb, 0xe5, 0x72, 0x77 };

    constexpr int connectTimeoutMs = 30000, answerTimeoutMs = 15000;
    constexpr int bankSelectWaitMs = 20;    // for the Program Change that belongs with it
    constexpr int ourMtu = 247;

    namespace att
    {
        constexpr uint8_t error = 0x01, mtuRequest = 0x02, mtuResponse = 0x03, findInformation = 0x04, readByType = 0x08,
                          read = 0x0a, readByGroupType = 0x10, write = 0x12, notification = 0x1b, indication = 0x1d,
                          confirmation = 0x1e, writeCommand = 0x52;

        constexpr uint16_t primaryService = 0x2800, characteristic = 0x2803, configuration = 0x2902;
        constexpr uint8_t canWriteWithoutResponse = 0x04, canNotify = 0x10;
    }

    uint8_t low (int n)     { return (uint8_t) (n & 0xff); }
    uint8_t high (int n)    { return (uint8_t) ((n >> 8) & 0xff); }
    uint16_t get16 (const std::vector<uint8_t>& b, size_t i)    { return (uint16_t) (b[i] | (b[i + 1] << 8)); }

    //==============================================================================
    class AlsaPort final : public BleMidiPort
    {
    public:
        AlsaPort (snd_seq_t* s, const juce::String& deviceName)
            : seq (s)
        {
            snd_seq_set_client_name (seq, deviceName.toRawUTF8());
            port = snd_seq_create_simple_port (seq, (deviceName + " Bluetooth").toRawUTF8(),
                                               SND_SEQ_PORT_CAP_READ | SND_SEQ_PORT_CAP_SUBS_READ | SND_SEQ_PORT_CAP_DUPLEX
                                                 | SND_SEQ_PORT_CAP_WRITE | SND_SEQ_PORT_CAP_SUBS_WRITE,
                                               SND_SEQ_PORT_TYPE_MIDI_GENERIC | SND_SEQ_PORT_TYPE_HARDWARE);
            snd_midi_event_new (maxMessageSize, &encoder);
            snd_midi_event_new (maxMessageSize, &decoder);
            snd_midi_event_no_status (decoder, 1);      // whole messages, no running status
            snd_seq_poll_descriptors (seq, &descriptor, 1, POLLIN);
        }

        ~AlsaPort() override
        {
            snd_midi_event_free (encoder);
            snd_midi_event_free (decoder);
            snd_seq_close (seq);
        }

        bool isValid() const                        { return port >= 0 && encoder != nullptr && decoder != nullptr; }
        int getFileDescriptor() const override      { return descriptor.fd; }

        void write (const juce::MidiMessage& m) override
        {
            auto* data = m.getRawData();
            auto left = (long) m.getRawDataSize();

            while (left > 0)
            {
                snd_seq_event_t event;
                snd_seq_ev_clear (&event);
                auto used = snd_midi_event_encode (encoder, data, left, &event);

                if (used <= 0)
                    break;

                data += used;
                left -= used;

                if (event.type == SND_SEQ_EVENT_NONE)
                    continue;

                snd_seq_ev_set_source (&event, (unsigned char) port);
                snd_seq_ev_set_subs (&event);
                snd_seq_ev_set_direct (&event);
                snd_seq_event_output_direct (seq, &event);
            }

            snd_midi_event_reset_encode (encoder);
        }

        std::vector<juce::MidiMessage> read() override
        {
            std::vector<juce::MidiMessage> messages;
            snd_seq_event_t* event = nullptr;

            while (true)
            {
                auto result = snd_seq_event_input (seq, &event);

                if (result == -ENOSPC)      // events were lost; go on with the next
                    continue;

                if (result < 0 || event == nullptr)
                    break;

                auto size = snd_midi_event_decode (decoder, buffer.data(), (long) buffer.size(), event);
                snd_midi_event_reset_decode (decoder);

                if (size > 0)
                    addMessage (messages, buffer.data(), (size_t) size);
            }

            return messages;
        }

    private:
        /** A long System Exclusive message comes in several events. */
        void addMessage (std::vector<juce::MidiMessage>& messages, const uint8_t* data, size_t size)
        {
            if (data[0] == 0xf0)
                sysEx.reset();

            if (data[0] == 0xf0 || (data[0] < 0x80 || data[0] == 0xf7))
            {
                sysEx.append (data, size);

                if (data[size - 1] == 0xf7)
                {
                    if (static_cast<const uint8_t*> (sysEx.getData())[0] == 0xf0)
                        messages.emplace_back (sysEx.getData(), (int) sysEx.getSize());

                    sysEx.reset();
                }

                return;
            }

            messages.emplace_back (data, (int) size);
        }

        static constexpr size_t maxMessageSize = 4096;

        snd_seq_t* seq;
        int port = -1;
        snd_midi_event_t* encoder = nullptr;
        snd_midi_event_t* decoder = nullptr;
        pollfd descriptor { -1, 0, 0 };
        std::array<uint8_t, maxMessageSize> buffer {};
        juce::MemoryBlock sysEx;
    };

    /** The kernel's sockaddr_l2, so that building needs no BlueZ headers. */
    struct AttAddress
    {
        AttAddress (const juce::String& address, bool isRandom)
            : type (isRandom ? 2 : 1)
        {
            auto parts = juce::StringArray::fromTokens (address, ":", {});

            for (int i = 0; i < 6 && parts.size() == 6; ++i)
                bytes[(size_t) (5 - i)] = (uint8_t) parts[i].getHexValue32();
        }

        sa_family_t family = AF_BLUETOOTH;
        uint16_t psm = 0;
        std::array<uint8_t, 6> bytes {};
        uint16_t channel = juce::ByteOrder::swapIfBigEndian ((uint16_t) 4);     // ATT's fixed channel
        uint8_t type;
    };
}

std::unique_ptr<BleMidiPort> createAlsaBleMidiPort (const juce::String& deviceName)
{
    snd_seq_t* seq = nullptr;

    if (snd_seq_open (&seq, "default", SND_SEQ_OPEN_DUPLEX, SND_SEQ_NONBLOCK) < 0)
        return {};

    auto port = std::make_unique<AlsaPort> (seq, deviceName);
    return port->isValid() ? std::move (port) : nullptr;
}

int openAttSocket (const juce::String& adapterAddress, bool adapterIsRandom,
                   const juce::String& deviceAddress, bool deviceIsRandom, bool secure)
{
    constexpr int l2cap = 0, solBluetooth = 274, btSecurity = 4;

    auto fd = ::socket (AF_BLUETOOTH, SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, l2cap);

    if (fd < 0)
        return -1;

    AttAddress local (adapterAddress, adapterIsRandom), remote (deviceAddress, deviceIsRandom);
    struct { uint8_t level, keySize; } security { (uint8_t) (secure ? 2 : 1), 0 };

    if (::bind (fd, reinterpret_cast<const sockaddr*> (&local), sizeof (local)) < 0
        || ::setsockopt (fd, solBluetooth, btSecurity, &security, sizeof (security)) < 0
        || (::connect (fd, reinterpret_cast<const sockaddr*> (&remote), sizeof (remote)) < 0 && errno != EINPROGRESS))
    {
        auto e = errno;
        ::close (fd);
        errno = e;
        return -1;
    }

    return fd;
}

//==============================================================================
BleMidiLink::BleMidiLink (int s, Callbacks c)
    : socket (s), wake (::eventfd (0, EFD_NONBLOCK | EFD_CLOEXEC)), callbacks (std::move (c))
{
    thread = std::thread ([this] { run(); });
}

BleMidiLink::~BleMidiLink()
{
    stopping = true;
    ::eventfd_write (wake, 1);
    thread.join();
    ::close (wake);
}

void BleMidiLink::run()
{
    Closed closed;

    try
    {
        waitForConnection();
        setUp();

        auto port = callbacks.makePort();

        if (port == nullptr)
            throw Closed { "Couldn't make a MIDI port for the device (is ALSA's sequencer available?)" };

        callbacks.onReady();
        exchangeMidi (*port);
    }
    catch (const Closed& c)
    {
        closed = c;
    }

    ::close (socket);

    if (! stopping)
        callbacks.onClosed (closed.reason, closed.error);
}

/** Waits for the socket. Returns whether anything happened; throws when stopping. */
bool BleMidiLink::wait (int extraDescriptor, short socketEvents, int timeoutMs)
{
    std::array<pollfd, 3> fds { { { wake, POLLIN, 0 }, { socket, socketEvents, 0 }, { extraDescriptor, POLLIN, 0 } } };
    auto result = ::poll (fds.data(), fds.size(), timeoutMs);

    if (stopping)
        throw Closed {};

    return result > 0;
}

void BleMidiLink::waitForConnection()
{
    if (! wait (-1, POLLOUT, connectTimeoutMs))
        throw Closed { "The device didn't answer", ETIMEDOUT };

    int error = 0;
    socklen_t size = sizeof (error);
    ::getsockopt (socket, SOL_SOCKET, SO_ERROR, &error, &size);

    if (error != 0)
        throw Closed { "Could not connect", error };
}

void BleMidiLink::send (const Bytes& data)
{
    while (::send (socket, data.data(), data.size(), MSG_NOSIGNAL) < 0)
    {
        if (errno == EINTR)
            continue;

        if (errno != EAGAIN || ! wait (-1, POLLOUT, answerTimeoutMs))
            throw Closed { "The connection was lost", errno };
    }
}

BleMidiLink::Bytes BleMidiLink::receive()
{
    Bytes data (1024);
    auto size = ::recv (socket, data.data(), data.size(), 0);

    if (size < 0 && (errno == EAGAIN || errno == EINTR))
        return {};

    if (size <= 0)
        throw Closed { "The connection was lost", size < 0 ? errno : ECONNRESET };

    data.resize ((size_t) size);
    auto op = data[0];

    if (op == att::notification || op == att::indication)
    {
        if (data.size() > 3 && get16 (data, 1) == valueHandle && onPacket != nullptr)
            onPacket (data.data() + 3, data.size() - 3);

        if (op == att::indication)
            send ({ att::confirmation });

        return {};
    }

    if (op == att::mtuRequest)
    {
        send ({ att::mtuResponse, low (ourMtu), high (ourMtu) });
        return {};
    }

    // Other requests (even numbers without the command bit): it's looking for services, and we have none.
    if ((op & 0x41) == 0 && op != att::confirmation)
    {
        constexpr uint8_t notSupported = 0x06;
        send ({ att::error, op, data.size() > 1 ? data[1] : (uint8_t) 0, data.size() > 2 ? data[2] : (uint8_t) 0, notSupported });
        return {};
    }

    return data;
}

BleMidiLink::Bytes BleMidiLink::request (const Bytes& data)
{
    send (data);
    auto end = juce::Time::getMillisecondCounterHiRes() + answerTimeoutMs;

    for (;;)
    {
        auto left = (int) (end - juce::Time::getMillisecondCounterHiRes());

        if (left <= 0 || ! wait (-1, POLLIN, left))
            throw Closed { "The device stopped answering", ETIMEDOUT };

        // An answer to this request: its own response, or an error about it.
        if (auto reply = receive(); ! reply.empty() && (reply[0] == data[0] + 1 || (reply[0] == att::error && reply.size() >= 5 && reply[1] == data[0])))
            return reply;
    }
}

void BleMidiLink::findMidiCharacteristic()
{
    // The MIDI service...
    uint16_t first = 0, last = 0;

    for (int start = 1; start <= 0xffff && first == 0;)
    {
        auto r = request ({ att::readByGroupType, low (start), high (start), 0xff, 0xff, low (att::primaryService), high (att::primaryService) });

        if (r[0] == att::error || r.size() < 2 || r[1] < 6 || r.size() < 2u + r[1])
            break;

        int end = 0;

        for (size_t i = 2; i + r[1] <= r.size(); i += r[1])
        {
            end = get16 (r, i + 2);

            if (r[1] == 20 && std::equal (midiService.begin(), midiService.end(), r.begin() + (long) i + 4))
            {
                first = get16 (r, i);
                last = (uint16_t) end;
            }
        }

        if (end < start)
            break;

        start = end + 1;
    }

    if (first == 0)
        throw Closed { "This device has no Bluetooth MIDI service" };

    // ...and its MIDI I/O characteristic, by the declarations (see the class comment).
    for (int start = first; start <= last;)
    {
        auto r = request ({ att::readByType, low (start), high (start), low (last), high (last), low (att::characteristic), high (att::characteristic) });

        if (r[0] == att::error || r.size() < 2 || r[1] < 7 || r.size() < 2u + r[1])
            break;

        int declaration = 0;

        for (size_t i = 2; i + r[1] <= r.size(); i += r[1])
        {
            declaration = get16 (r, i);

            if (valueHandle != 0)
            {
                characteristicEnd = (uint16_t) (declaration - 1);
                return;
            }

            if (r[1] == 21 && std::equal (midiCharacteristic.begin(), midiCharacteristic.end(), r.begin() + (long) i + 5))
            {
                properties = r[i + 2];
                valueHandle = get16 (r, i + 3);
                characteristicEnd = last;
            }
        }

        if (declaration < start)
            break;

        start = declaration + 1;
    }

    if (valueHandle == 0)
        throw Closed { "The device's MIDI service has no MIDI characteristic" };
}

/** The descriptor that turns notifications on. */
uint16_t BleMidiLink::findConfiguration (uint16_t first, uint16_t last)
{
    for (int start = first; start <= last;)
    {
        auto r = request ({ att::findInformation, low (start), high (start), low (last), high (last) });

        if (r[0] == att::error || r.size() < 6)
            break;

        const size_t size = r[1] == 1 ? 4 : 18;
        int handle = 0;

        for (size_t i = 2; i + size <= r.size(); i += size)
        {
            handle = get16 (r, i);

            if (size == 4 && get16 (r, i + 2) == att::configuration)
                return (uint16_t) handle;
        }

        if (handle < start)
            break;

        start = handle + 1;
    }

    return 0;
}

void BleMidiLink::setUp()
{
    if (auto r = request ({ att::mtuRequest, low (ourMtu), high (ourMtu) }); r[0] == att::mtuResponse && r.size() >= 3)
        mtu = juce::jlimit (23, ourMtu, (int) get16 (r, 1));

    findMidiCharacteristic();

    // The specification has the computer read it first, so that a device that wants encryption asks for it.
    request ({ att::read, low (valueHandle), high (valueHandle) });

    auto configuration = (properties & att::canNotify) != 0 && valueHandle < characteristicEnd
                            ? findConfiguration ((uint16_t) (valueHandle + 1), characteristicEnd) : (uint16_t) 0;

    if (configuration == 0)
        throw Closed { "The device's MIDI characteristic can't send notes" };

    if (auto r = request ({ att::write, low (configuration), high (configuration), 1, 0 }); r[0] == att::error)
        throw Closed { "The device refused the MIDI connection (ATT error " + juce::String (r[4]) + ")" };
}

void BleMidiLink::exchangeMidi (BleMidiPort& port)
{
    BleMidiPacketDecoder decoder;
    onPacket = [&] (const uint8_t* data, size_t size)
    {
        decoder.decode (data, size, [&] (const juce::MidiMessage& m) { port.write (m); });
    };

    std::vector<juce::MidiMessage> toSend;

    for (;;)
    {
        // Bank Selects wait a moment for their Program Change: they must share a packet (encodeBleMidi).
        auto holding = ! toSend.empty() && isBankSelect (toSend.back());
        auto happened = wait (port.getFileDescriptor(), POLLIN, holding ? bankSelectWaitMs : -1);

        // Only answers to written values come here; there's nothing to do with them.
        receive();

        auto messages = port.read();
        toSend.insert (toSend.end(), messages.begin(), messages.end());

        if (toSend.empty() || (happened && isBankSelect (toSend.back())))
            continue;

        for (const auto& packet : encodeBleMidi (toSend, (size_t) (mtu - 3), juce::Time::getMillisecondCounter()))
        {
            auto op = (properties & att::canWriteWithoutResponse) != 0 ? att::writeCommand : att::write;
            Bytes data { op, low (valueHandle), high (valueHandle) };
            data.insert (data.end(), packet.begin(), packet.end());

            if (op == att::write)
                request (data);
            else
                send (data);
        }

        toSend.clear();
    }
}

} // namespace purrlude
