#include <catch2/catch_test_macros.hpp>
#include <juce_audio_devices/juce_audio_devices.h>
#include <juce_events/juce_events.h>

#include <gio/gio.h>

#include <cerrno>
#include <map>
#include <mutex>
#include <thread>

#include <poll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <unistd.h>

#include "devices/BleMidiService_linux.h"

/*  The Linux Bluetooth backend against a stand-in BlueZ: a private D-Bus (needs dbus-daemon;
    skipped without it) with an object tree like bluetoothd's, and a stand-in keyboard on a socket
    pair. Only what the backend uses.
*/

using namespace purrlude;

namespace
{
    constexpr const char* adapterPath = "/org/bluez/hci0";
    constexpr const char* devicePath  = "/org/bluez/hci0/dev_AA_BB_CC_DD_EE_FF";
    constexpr const char* deviceId    = "AA:BB:CC:DD:EE:FF";
    constexpr const char* midiUuid    = "03b80e5a-ede8-4b33-a751-6ce34ec4c700";

    constexpr const char* introspection = R"(<node>
      <interface name="org.freedesktop.DBus.ObjectManager">
        <method name="GetManagedObjects"><arg type="a{oa{sa{sv}}}" direction="out"/></method>
      </interface>
      <interface name="org.bluez.Adapter1">
        <method name="StartDiscovery"/><method name="StopDiscovery"/>
        <method name="SetDiscoveryFilter"><arg type="a{sv}" direction="in"/></method>
        <method name="RemoveDevice"><arg type="o" direction="in"/></method>
      </interface>
      <interface name="org.bluez.Device1">
        <method name="Pair"/><method name="Connect"/><method name="Disconnect"/>
      </interface></node>)";

    class FakeBlueZ
    {
    public:
        explicit FakeBlueZ (const juce::String& busAddress) : address (busAddress)
        {
            thread = std::thread ([this] { run(); });
            started.wait();
        }

        ~FakeBlueZ()
        {
            invoke ([this] { g_main_loop_quit (loop); });
            thread.join();
            g_main_loop_unref (loop);
            g_main_context_unref (context);
        }

        /** A MIDI keyboard comes into range, and another kind of device. */
        void addDevices (bool isPaired = false)
        {
            invoke ([this, isPaired]
            {
                deviceExists = true;
                paired = isPaired;
                emit ("/", "org.freedesktop.DBus.ObjectManager", "InterfacesAdded",
                      g_variant_new ("(o@a{sa{sv}})", devicePath, deviceInterfaces()));
                emit ("/", "org.freedesktop.DBus.ObjectManager", "InterfacesAdded",
                      g_variant_new_parsed ("(objectpath '/org/bluez/hci0/dev_11_22_33_44_55_66', "
                                            "{'org.bluez.Device1': {'Name': <'Headphones'>, 'RSSI': <int16 -40>, "
                                            "'UUIDs': <['0000110b-0000-1000-8000-00805f9b34fb']>}})"));
            });
        }

        void setPowered (bool on)
        {
            invoke ([this, on] { powered = on; changed (adapterPath, "org.bluez.Adapter1", "Powered", on); });
        }

        /** BlueZ connects to the (paired) device by itself. */
        void connectByItself()     { invoke ([this] { setConnected (true); }); }

        juce::StringArray getCalls() const              { const std::scoped_lock l (lock); return calls; }
        void setError (const juce::String& method, const juce::String& error)   { const std::scoped_lock l (lock); errors[method] = error; }

    private:
        void run()
        {
            g_main_context_push_thread_default (context);
            connection = g_dbus_connection_new_for_address_sync (address.toRawUTF8(),
                             (GDBusConnectionFlags) (G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT | G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION),
                             nullptr, nullptr, nullptr);

            auto* node = g_dbus_node_info_new_for_xml (introspection, nullptr);
            GDBusInterfaceVTable vtable {};
            vtable.method_call = [] (GDBusConnection*, const gchar*, const gchar*, const gchar*, const gchar* method,
                                     GVariant*, GDBusMethodInvocation* invocation, gpointer self)
            {
                static_cast<FakeBlueZ*> (self)->handle (method, invocation);
            };

            g_dbus_connection_register_object (connection, "/", node->interfaces[0], &vtable, this, nullptr, nullptr);
            g_dbus_connection_register_object (connection, adapterPath, node->interfaces[1], &vtable, this, nullptr, nullptr);
            g_dbus_connection_register_object (connection, devicePath, node->interfaces[2], &vtable, this, nullptr, nullptr);
            g_variant_unref (g_dbus_connection_call_sync (connection, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus",
                                                          "RequestName", g_variant_new ("(su)", "org.bluez", 0u), nullptr,
                                                          G_DBUS_CALL_FLAGS_NONE, -1, nullptr, nullptr));
            started.signal();
            g_main_loop_run (loop);

            g_dbus_node_info_unref (node);
            g_dbus_connection_close_sync (connection, nullptr, nullptr);
            g_object_unref (connection);
            g_main_context_pop_thread_default (context);
        }

        void invoke (std::function<void()> fn)
        {
            auto* source = g_idle_source_new();
            g_source_set_callback (source, [] (gpointer f) -> gboolean { (*static_cast<std::function<void()>*> (f))(); return G_SOURCE_REMOVE; },
                                   new std::function<void()> (std::move (fn)), [] (gpointer f) { delete static_cast<std::function<void()>*> (f); });
            g_source_attach (source, context);
            g_source_unref (source);
        }

        void emit (const char* path, const char* interface, const char* signal, GVariant* args)
        {
            g_dbus_connection_emit_signal (connection, nullptr, path, interface, signal, args, nullptr);
        }

        void changed (const char* path, const char* interface, const char* property, bool value)
        {
            emit (path, "org.freedesktop.DBus.Properties", "PropertiesChanged",
                  g_variant_new_parsed ("(%s, {%s: <%b>}, @as [])", interface, property, (gboolean) value));
        }

        void setConnected (bool now)
        {
            connected = now;
            changed (devicePath, "org.bluez.Device1", "Connected", now);
        }

        GVariant* deviceInterfaces() const
        {
            return g_variant_new_parsed ("{'org.bluez.Device1': {'Name': <'GO:KEYS 5 MIDI'>, 'Address': <'AA:BB:CC:DD:EE:FF'>, 'AddressType': <'random'>, 'RSSI': <int16 -55>, "
                                         "'Paired': <%b>, 'Connected': <%b>, 'UUIDs': <[%s]>}}",
                                         (gboolean) paired, (gboolean) connected, midiUuid);
        }

        void handle (const juce::String& method, GDBusMethodInvocation* invocation)
        {
            if (method == "GetManagedObjects")
            {
                GVariantBuilder b;
                g_variant_builder_init (&b, G_VARIANT_TYPE ("a{oa{sa{sv}}}"));
                g_variant_builder_add (&b, "{o@a{sa{sv}}}", adapterPath,
                                       g_variant_new_parsed ("{'org.bluez.Adapter1': {'Powered': <%b>, 'Address': <'00:11:22:33:44:55'>, 'AddressType': <'public'>}}", (gboolean) powered));

                if (deviceExists)
                    g_variant_builder_add (&b, "{o@a{sa{sv}}}", devicePath, deviceInterfaces());

                g_dbus_method_invocation_return_value (invocation, g_variant_new ("(a{oa{sa{sv}}})", &b));
                return;
            }

            juce::String error;

            {
                const std::scoped_lock l (lock);
                calls.add (method);
                error = errors[method];
            }

            if (error.isNotEmpty())
            {
                g_dbus_method_invocation_return_dbus_error (invocation, ("org.bluez.Error." + error).toRawUTF8(), "stand-in error");
                return;
            }

            if (method == "Pair")
            {
                paired = true;
                changed (devicePath, "org.bluez.Device1", "Paired", true);
                setConnected (true);
            }
            else if (method == "Disconnect")    setConnected (false);
            else if (method == "RemoveDevice")
            {
                setConnected (false);
                deviceExists = false;
                emit ("/", "org.freedesktop.DBus.ObjectManager", "InterfacesRemoved",
                      g_variant_new_parsed ("(%o, ['org.bluez.Device1'])", devicePath));
            }

            g_dbus_method_invocation_return_value (invocation, nullptr);
        }

        const juce::String address;
        GMainContext* context = g_main_context_new();
        GMainLoop* loop = g_main_loop_new (context, false);
        GDBusConnection* connection = nullptr;
        juce::WaitableEvent started;

        bool powered = true, deviceExists = false, paired = false, connected = false;   // on the thread

        mutable std::mutex lock;
        juce::StringArray calls;
        std::map<juce::String, juce::String> errors;
        std::thread thread;
    };

    /** Answers like a Roland GO:KEYS 5 (recorded from one): its MIDI service has two more
        characteristics, and Find Information gives the wrong types for all three.
    */
    class FakeKeyboard
    {
    public:
        explicit FakeKeyboard (bool hasMidi = true) : midi (hasMidi)
        {
            REQUIRE (::socketpair (AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK, 0, sockets) == 0);
            thread = std::thread ([this] { run(); });
        }

        ~FakeKeyboard()
        {
            turnOff();
            ::close (sockets[0]);
        }

        int takeSocket()    { return sockets[1]; }

        void turnOff()
        {
            stopping = true;

            if (thread.joinable())
                thread.join();

            ::shutdown (sockets[0], SHUT_RDWR);
        }

        void play (const juce::String& hex)     { send ("1b 0c 00 " + hex); }
        juce::StringArray getWritten() const    { const std::scoped_lock l (lock); return written; }
        std::atomic<bool> subscribed { false }, closed { false };

    private:
        void send (const juce::String& hex)
        {
            juce::MemoryBlock data;
            data.loadFromHexString (hex);
            ::send (sockets[0], data.getData(), data.getSize(), MSG_NOSIGNAL);
        }

        void run()
        {
            send ("02 60 00");      // it asks for our MTU too
            send ("10 01 00 ff ff 00 28");    // and for our services

            while (! stopping && ! closed)
            {
                pollfd fd { sockets[0], POLLIN, 0 };
                uint8_t data[512];

                if (::poll (&fd, 1, 20) <= 0)
                    continue;

                if (auto size = ::recv (sockets[0], data, sizeof (data), 0); size > 0)
                    answer (data, (int) size);
                else if (size == 0)
                    closed = true;
            }
        }

        void answer (const uint8_t* data, int size)
        {
            auto handle = size >= 3 ? data[1] | (data[2] << 8) : 0;
            auto notFound = "01 " + juce::String::toHexString (data, juce::jmin (3, size)) + " 0a";

            switch (data[0])
            {
                case 0x02:  send ("03 60 00"); break;

                case 0x10:
                    if (handle <= 1)        send ("11 06 01 00 03 00 00 18");
                    else if (handle <= 7 && midi)
                                            send ("11 14 07 00 0f 00 00 c7 c4 4e e3 6c 51 a7 33 4b e8 ed 5a 0e b8 03");
                    else if (handle <= 0x21)   send ("11 06 21 00 23 00 01 18 31 00 41 00 0a 18");
                    else                    send (notFound);
                    break;

                case 0x08:
                    if (handle <= 8)        send ("09 15 08 00 18 09 00 18 03 a6 28 5e d8 ec 91 1c 48 a3 ac 43 53 53 49 "
                                                  "0b 00 1e 0c 00 f3 6b 10 9d 66 f2 a9 a1 12 41 68 38 db e5 72 77 "
                                                  "0e 00 08 0f 00 b3 9b 72 34 be ec d4 a8 f4 43 41 88 43 53 53 49");
                    else                    send (notFound);
                    break;

                case 0x04:
                    if (handle == 0x0d)     send ("05 01 0d 00 02 29");
                    else                    send (notFound);
                    break;

                case 0x0a:  send ("0b 00 00 00 00 00"); break;

                case 0x12:
                    subscribed = handle == 0x0d && size == 5 && data[3] == 1;
                    send ("13");
                    break;

                case 0x52:
                {
                    const std::scoped_lock l (lock);
                    // Without the two timestamps at the start.
                    written.add (juce::String::toHexString (data + 5, size - 5));
                    break;
                }

                default: break;
            }
        }

        int sockets[2] {};
        const bool midi;
        std::atomic<bool> stopping { false };
        mutable std::mutex lock;
        juce::StringArray written;
        std::thread thread;
    };

    /** What the link's port received, and what it's to send. */
    struct PortLog
    {
        void send (const juce::MidiMessage& m)
        {
            const std::scoped_lock l (lock);
            toSend.push_back (m);
            ::eventfd_write (event, 1);
        }

        juce::StringArray getReceived() const   { const std::scoped_lock l (lock); return received; }

        int event = ::eventfd (0, EFD_NONBLOCK);
        std::atomic<bool> open { false };
        mutable std::mutex lock;
        juce::StringArray received;
        std::vector<juce::MidiMessage> toSend;
    };

    struct FakePort final : BleMidiPort
    {
        explicit FakePort (PortLog& l) : log (l)    { log.open = true; }
        ~FakePort() override                        { log.open = false; }

        void write (const juce::MidiMessage& m) override
        {
            const std::scoped_lock l (log.lock);
            log.received.add (juce::String::toHexString (m.getRawData(), m.getRawDataSize()));
        }

        int getFileDescriptor() const override      { return log.event; }

        std::vector<juce::MidiMessage> read() override
        {
            const std::scoped_lock l (log.lock);
            eventfd_t value;
            ::eventfd_read (log.event, &value);
            return std::exchange (log.toSend, {});
        }

        PortLog& log;
    };

    struct PrivateBus
    {
        PrivateBus()
        {
            if (! daemon.start (juce::StringArray { "dbus-daemon", "--session", "--nofork", "--print-address=1" }, juce::ChildProcess::wantStdOut))
                return;

            char c = 0;

            while (daemon.readProcessOutput (&c, 1) == 1 && c != '\n')
                address << juce::String::charToString ((juce::juce_wchar) c);
        }

        ~PrivateBus()   { daemon.kill(); }

        juce::ChildProcess daemon;
        juce::String address;
    };

    struct Fixture
    {
        Fixture()
        {
            if (bus.address.isEmpty())
                SKIP ("No dbus-daemon");

            bluez = std::make_unique<FakeBlueZ> (bus.address);
        }

        void makeService()
        {
            LinuxBleMidiOptions options;
            options.busAddress = bus.address;
            options.settleMs = 200;
            options.makePort = [this] (const juce::String&) { return std::make_unique<FakePort> (port); };
            options.openSocket = [this] (const LinuxBleMidiOptions::Address& a)
            {
                opened = a;

                if (! socketErrors.empty())
                {
                    errno = socketErrors.front();
                    socketErrors.erase (socketErrors.begin());
                    return -1;
                }

                keyboard = std::make_unique<FakeKeyboard> (hasMidi);
                return keyboard->takeSocket();
            };
            service = createLinuxBleMidiService (options);
            service->onError = [this] (const juce::String&, const juce::String& m) { errors.add (m); };
        }

        static bool waitUntil (const std::function<bool()>& condition)
        {
            for (int i = 0; i < 250 && ! condition(); ++i)
                juce::MessageManager::getInstance()->runDispatchLoopUntil (20);

            return condition();
        }

        BleMidiDevice device() const
        {
            auto all = service->getDevices();
            return all.empty() ? BleMidiDevice() : all.front();
        }

        void findKeyboard (bool paired = false)
        {
            makeService();
            service->startScan();
            REQUIRE (waitUntil ([&] { return service->isAvailable() && bluez->getCalls().contains ("StartDiscovery"); }));
            bluez->addDevices (paired);
            REQUIRE (waitUntil ([&] { return device().id == deviceId; }));
        }

        juce::ScopedJuceInitialiser_GUI juceInit;
        PrivateBus bus;
        std::unique_ptr<FakeBlueZ> bluez;
        LinuxBleMidiOptions::Address opened;
        std::vector<int> socketErrors;      // for the next attempts to connect
        bool hasMidi = true;
        std::unique_ptr<FakeKeyboard> keyboard;
        PortLog port;
        std::unique_ptr<BleMidiService> service;
        juce::StringArray errors;
    };
}

TEST_CASE ("BlueZ: a scan lists MIDI devices only", "[devices][ble][bluez]")
{
    Fixture f;
    f.findKeyboard();

    juce::MessageManager::getInstance()->runDispatchLoopUntil (300);
    REQUIRE (f.service->getDevices().size() == 1);
    REQUIRE (f.device().name == "GO:KEYS 5 MIDI");
    REQUIRE (f.device().rssi == -55);
    REQUIRE_FALSE (f.device().paired);
    REQUIRE_FALSE (f.device().connected);

    f.service->stopScan();
    REQUIRE (f.waitUntil ([&] { return f.bluez->getCalls().contains ("StopDiscovery"); }));
    REQUIRE (f.errors.isEmpty());
}

TEST_CASE ("BlueZ: connecting pairs first, has BlueZ let go, then plays", "[devices][ble][bluez]")
{
    Fixture f;
    f.findKeyboard();
    f.service->connect (deviceId);
    REQUIRE (f.device().connecting);

    REQUIRE (f.waitUntil ([&] { return f.device().connected && ! f.device().connecting; }));
    REQUIRE (f.waitUntil ([&] { return f.device().paired; }));
    REQUIRE (f.errors.isEmpty());
    REQUIRE (f.port.open);
    REQUIRE (f.keyboard->subscribed);
    REQUIRE (f.opened.adapter == "00:11:22:33:44:55");
    REQUIRE (f.opened.device == "AA:BB:CC:DD:EE:FF");
    REQUIRE (f.opened.deviceIsRandom);
    REQUIRE_FALSE (f.opened.adapterIsRandom);

    auto calls = f.bluez->getCalls();
    REQUIRE (calls.indexOf ("StopDiscovery") < calls.indexOf ("Pair"));     // the scan pauses
    REQUIRE (calls.indexOf ("Pair") < calls.indexOf ("Disconnect"));
    REQUIRE (f.waitUntil ([&] { return f.bluez->getCalls().strings.getLast() == "StartDiscovery"; }));    // and goes on

    SECTION ("notes from the keyboard")
    {
        f.keyboard->play ("9a e8 90 34 1e");
        f.keyboard->play ("aa d1 80 44 40 d1 80 3f 40");
        REQUIRE (f.waitUntil ([&] { return f.port.getReceived().size() == 3; }));
        REQUIRE (f.port.getReceived() == juce::StringArray { "90 34 1e", "80 44 40", "80 3f 40" });
    }

    SECTION ("notes and tones to the keyboard")
    {
        f.port.send (juce::MidiMessage::noteOn (4, 60, (juce::uint8) 100));
        REQUIRE (f.waitUntil ([&] { return f.keyboard->getWritten().size() == 1; }));
        REQUIRE (f.keyboard->getWritten()[0] == "93 3c 64");

        // Sent one by one, but a GO:KEYS needs them in one packet.
        f.port.send (juce::MidiMessage::controllerEvent (4, 0, 71));
        f.port.send (juce::MidiMessage::controllerEvent (4, 32, 0));
        f.port.send (juce::MidiMessage::programChange (4, 5));
        REQUIRE (f.waitUntil ([&] { return f.keyboard->getWritten().size() >= 2; }));
        juce::MessageManager::getInstance()->runDispatchLoopUntil (100);
        REQUIRE (f.keyboard->getWritten().size() == 2);
        REQUIRE (f.keyboard->getWritten()[1].startsWith ("b3 00 47"));
        REQUIRE (f.keyboard->getWritten()[1].endsWith ("c3 05"));
    }

    SECTION ("disconnecting")
    {
        f.service->disconnect (deviceId);
        REQUIRE_FALSE (f.device().connected);
        REQUIRE_FALSE (f.port.open);
        REQUIRE (f.waitUntil ([&] { return f.keyboard->closed.load(); }));
        REQUIRE (f.service->getDevices().size() == 1);

        // And again: it's paired now.
        f.service->connect (deviceId);
        REQUIRE (f.waitUntil ([&] { return f.device().connected; }));
        auto all = f.bluez->getCalls();
        REQUIRE (all.indexOf ("Pair", false, all.indexOf ("Pair") + 1) < 0);
    }

    SECTION ("a dropped connection")
    {
        f.keyboard->turnOff();
        REQUIRE (f.waitUntil ([&] { return ! f.device().connected; }));
        REQUIRE_FALSE (f.port.open);
        REQUIRE (f.service->getDevices().size() == 1);
    }

    SECTION ("forgetting")
    {
        f.service->forget (deviceId);
        REQUIRE_FALSE (f.port.open);
        REQUIRE (f.waitUntil ([&] { return f.bluez->getCalls().contains ("RemoveDevice"); }));
        juce::MessageManager::getInstance()->runDispatchLoopUntil (300);
        REQUIRE (f.service->getDevices().empty());
    }

    SECTION ("closing")
    {
        f.service = nullptr;
        REQUIRE_FALSE (f.port.open);
        REQUIRE (f.waitUntil ([&] { return f.keyboard->closed.load(); }));
    }

    REQUIRE (f.errors.isEmpty());
}

TEST_CASE ("BlueZ: a paired device connects without pairing again", "[devices][ble][bluez]")
{
    Fixture f;
    f.findKeyboard (true);

    SECTION ("free")                        {}
    SECTION ("BlueZ has it")
    {
        f.bluez->connectByItself();
        juce::MessageManager::getInstance()->runDispatchLoopUntil (300);
        REQUIRE_FALSE (f.device().connected);       // not by us
    }
    SECTION ("BlueZ takes it just before")  { f.socketErrors = { EBUSY }; }

    f.service->connect (deviceId);
    REQUIRE (f.waitUntil ([&] { return f.device().connected; }));
    REQUIRE (f.opened.paired);
    REQUIRE_FALSE (f.bluez->getCalls().contains ("Pair"));
    REQUIRE (f.errors.isEmpty());
}

TEST_CASE ("BlueZ: a device that can't pair connects anyway", "[devices][ble][bluez]")
{
    Fixture f;
    f.findKeyboard();
    f.bluez->setError ("Pair", "AuthenticationFailed");
    f.service->connect (deviceId);
    REQUIRE (f.waitUntil ([&] { return f.device().connected; }));
    REQUIRE_FALSE (f.opened.paired);
    REQUIRE (f.errors.isEmpty());
}

TEST_CASE ("BlueZ: failures are reported once", "[devices][ble][bluez]")
{
    Fixture f;
    f.findKeyboard();
    juce::String expected;

    SECTION ("pairing refused")     { f.bluez->setError ("Pair", "AuthenticationRejected"); expected = "refused"; }
    SECTION ("no answer")           { f.socketErrors = { EHOSTDOWN }; expected = "didn't answer"; }
    SECTION ("BlueZ won't let go")  { f.socketErrors = { EBUSY, EBUSY }; expected = "is using the device"; }
    SECTION ("no MIDI service")     { f.hasMidi = false; expected = "no Bluetooth MIDI service"; }

    f.service->connect (deviceId);
    REQUIRE (f.waitUntil ([&] { return ! f.errors.isEmpty(); }));
    juce::MessageManager::getInstance()->runDispatchLoopUntil (500);
    REQUIRE (f.errors.size() == 1);
    REQUIRE (f.errors[0].contains (expected));
    REQUIRE_FALSE (f.device().connecting);
    REQUIRE_FALSE (f.device().connected);
}

TEST_CASE ("A Bluetooth device's ALSA port is one JUCE lists and can use", "[devices][ble][bluez]")
{
    juce::ScopedJuceInitialiser_GUI juceInit;
    auto port = createAlsaBleMidiPort ("Purrlude Test Keys");

    if (port == nullptr)
        SKIP ("No ALSA sequencer");

    auto find = [] (const juce::Array<juce::MidiDeviceInfo>& devices)
    {
        for (const auto& d : devices)
            if (d.name == "Purrlude Test Keys Bluetooth")
                return d.identifier;

        return juce::String();
    };

    struct Receiver final : juce::MidiInputCallback
    {
        void handleIncomingMidiMessage (juce::MidiInput*, const juce::MidiMessage& m) override
        {
            const std::scoped_lock l (lock);
            received.add (juce::String::toHexString (m.getRawData(), m.getRawDataSize()));
        }

        int size() const    { const std::scoped_lock l (lock); return received.size(); }

        mutable std::mutex lock;
        juce::StringArray received;
    } receiver;

    auto input = juce::MidiInput::openDevice (find (juce::MidiInput::getAvailableDevices()), &receiver);
    auto output = juce::MidiOutput::openDevice (find (juce::MidiOutput::getAvailableDevices()));
    REQUIRE (input != nullptr);
    REQUIRE (output != nullptr);
    input->start();

    port->write (juce::MidiMessage::noteOn (1, 60, (juce::uint8) 100));
    port->write (juce::MidiMessage::pitchWheel (1, 9000));
    REQUIRE (Fixture::waitUntil ([&] { return receiver.size() == 2; }));
    REQUIRE (receiver.received == juce::StringArray { "90 3c 64", "e0 28 46" });

    juce::MemoryBlock sysEx;
    sysEx.loadFromHexString ("f0 41 10 00 f7");
    output->sendMessageNow (juce::MidiMessage::programChange (4, 5));
    output->sendMessageNow (juce::MidiMessage::controllerEvent (4, 7, 90));
    output->sendMessageNow (juce::MidiMessage (sysEx.getData(), (int) sysEx.getSize()));

    juce::StringArray sent;
    REQUIRE (Fixture::waitUntil ([&]
    {
        for (const auto& m : port->read())
            sent.add (juce::String::toHexString (m.getRawData(), m.getRawDataSize()));

        return sent.size() >= 3;
    }));
    REQUIRE (sent == juce::StringArray { "c3 05", "b3 07 5a", "f0 41 10 00 f7" });
}

TEST_CASE ("BlueZ: turning Bluetooth off and on, and BlueZ going away", "[devices][ble][bluez]")
{
    Fixture f;
    f.findKeyboard();

    f.bluez->setPowered (false);
    REQUIRE (f.waitUntil ([&] { return ! f.service->isAvailable(); }));
    REQUIRE_FALSE (f.service->isScanning());
    REQUIRE (f.errors == juce::StringArray { "Bluetooth is turned off" });

    f.bluez->setPowered (true);
    REQUIRE (f.waitUntil ([&] { return f.service->isAvailable(); }));

    f.bluez = nullptr;
    REQUIRE (f.waitUntil ([&] { return ! f.service->isAvailable(); }));

    f.bluez = std::make_unique<FakeBlueZ> (f.bus.address);
    REQUIRE (f.waitUntil ([&] { return f.service->isAvailable(); }));
}
