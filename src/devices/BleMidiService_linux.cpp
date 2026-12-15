#include "BleMidiService_linux.h"

#include <juce_events/juce_events.h>

#include <gio/gio.h>

#include <cerrno>
#include <cstring>
#include <map>
#include <optional>
#include <thread>

/*  Linux Bluetooth LE MIDI backend.

    BlueZ (bluetoothd), over D-Bus, scans and pairs. The MIDI connection is our own: a BleMidiLink,
    which publishes the device as an ALSA sequencer port, "<device name> Bluetooth", that JUCE lists
    like any other MIDI port. BlueZ's own MIDI profile makes the same port, but it can't read every
    device (see BleMidiLink), isn't in every build, and while it has the device nothing else can
    read it. So if BlueZ is connected to a device (it connects to pair, and may reconnect a paired
    device by itself), it's told to let go first.

    Pairing that needs an answer (a PIN) is handled by the desktop's own Bluetooth agent.

    Threading: BlueZClient owns a thread with a GLib main context, and all D-Bus objects are only
    touched there. It copies plain data (Snapshot) and posts it to the message thread through a
    WeakReference, which is where the service's state lives.
*/

namespace purrlude
{

namespace
{
    constexpr const char* bluezName        = "org.bluez";
    constexpr const char* adapterInterface = "org.bluez.Adapter1";
    constexpr const char* deviceInterface  = "org.bluez.Device1";
    constexpr const char* midiServiceUuid  = "03b80e5a-ede8-4b33-a751-6ce34ec4c700";

    constexpr int pairTimeoutMs        = 60000;   // the user may have to answer the desktop's prompt
    constexpr int disconnectTimeoutMs  = 15000;
    constexpr int staleDeviceTimeoutMs = 30000;
    constexpr int publishDelayMs       = 100;     // signal strengths arrive in bursts

    struct Unref
    {
        void operator() (gpointer p) const      { g_object_unref (p); }
        void operator() (GVariant* p) const     { g_variant_unref (p); }
        void operator() (GError* p) const       { g_error_free (p); }
        void operator() (char* p) const         { g_free (p); }
    };

    template <typename T>
    using Ref = std::unique_ptr<T, Unref>;

    struct DeviceState
    {
        juce::String path, name, address;
        std::optional<int> rssi;    ///< Only while a scan sees the device
        bool randomAddress = false, paired = false, connected = false;
    };

    struct Snapshot
    {
        juce::String adapterPath;   ///< Empty if there's no adapter
        juce::String adapterAddress;
        bool adapterIsRandom = false;
        juce::String problem;       ///< Why Bluetooth can't be used; empty if it can
        std::vector<DeviceState> devices;
    };

    struct CallResult
    {
        bool ok = false;
        juce::String errorName, errorMessage;
    };

    GVariant* getProperty (GDBusInterface* proxy, const char* name, const GVariantType* type)
    {
        auto* value = g_dbus_proxy_get_cached_property (G_DBUS_PROXY (proxy), name);

        if (value != nullptr && ! g_variant_is_of_type (value, type))
        {
            g_variant_unref (value);
            return nullptr;
        }

        return value;
    }

    bool getBool (GDBusInterface* proxy, const char* name)
    {
        Ref<GVariant> v (getProperty (proxy, name, G_VARIANT_TYPE_BOOLEAN));
        return v != nullptr && g_variant_get_boolean (v.get());
    }

    juce::String getString (GDBusInterface* proxy, const char* name)
    {
        Ref<GVariant> v (getProperty (proxy, name, G_VARIANT_TYPE_STRING));
        return v != nullptr ? juce::String::fromUTF8 (g_variant_get_string (v.get(), nullptr)) : juce::String();
    }

    bool hasMidiService (GDBusInterface* proxy)
    {
        Ref<GVariant> v (getProperty (proxy, "UUIDs", G_VARIANT_TYPE_STRING_ARRAY));

        if (v == nullptr)
            return false;

        for (gsize i = 0; i < g_variant_n_children (v.get()); ++i)
        {
            Ref<GVariant> uuid (g_variant_get_child_value (v.get(), i));

            if (g_ascii_strcasecmp (g_variant_get_string (uuid.get(), nullptr), midiServiceUuid) == 0)
                return true;
        }

        return false;
    }

    //==============================================================================
    /** The D-Bus side. Its callbacks are called on its own thread. */
    class BlueZClient
    {
    public:
        BlueZClient (juce::String address, std::function<void (Snapshot)> snapshotCallback)
            : busAddress (std::move (address)), onSnapshot (std::move (snapshotCallback)),
              context (g_main_context_new()), cancellable (g_cancellable_new())
        {
            thread = std::thread ([this] { run(); });
        }

        /** No callbacks come after this returns. */
        ~BlueZClient()
        {
            stopping = true;
            g_cancellable_cancel (cancellable.get());
            g_main_context_wakeup (context);
            thread.join();
            g_main_context_unref (context);
        }

        /** Calls a method of a BlueZ object. A null parameters means none. */
        void call (juce::String path, const char* interface, const char* method, GVariant* parameters,
                   int timeoutMs, std::function<void (CallResult)> done)
        {
            // Sunk here, so that it's released if the call is never made.
            std::shared_ptr<GVariant> args (parameters != nullptr ? g_variant_ref_sink (parameters) : nullptr,
                                            [] (GVariant* v) { if (v != nullptr) g_variant_unref (v); });

            auto send = [this, path, interface, method, args, timeoutMs, callback = std::move (done)]() mutable
            {
                if (connection == nullptr)
                {
                    if (callback != nullptr)
                        callback ({ false, {}, "The system's D-Bus isn't running" });

                    return;
                }

                ++pendingCalls;
                g_dbus_connection_call (connection.get(), bluezName, path.toRawUTF8(), interface, method, args.get(),
                                        nullptr, G_DBUS_CALL_FLAGS_NONE, timeoutMs, cancellable.get(), callFinished,
                                        new PendingCall { *this, std::move (callback) });
            };

            // Calls made on the thread go at once: pausing a scan has to come before the pairing queued after it.
            if (g_main_context_is_owner (context))
                send();
            else
                post (std::move (send));
        }

        void setScanning (bool shouldScan)
        {
            post ([this, shouldScan] { wantsScan = shouldScan; applyScanState(); });
        }

    private:
        struct PendingCall
        {
            BlueZClient& owner;
            std::function<void (CallResult)> done;
        };

        static void callFinished (GObject* source, GAsyncResult* result, gpointer data)
        {
            std::unique_ptr<PendingCall> pending (static_cast<PendingCall*> (data));
            --pending->owner.pendingCalls;

            GError* e = nullptr;
            Ref<GVariant> reply (g_dbus_connection_call_finish (G_DBUS_CONNECTION (source), result, &e));
            Ref<GError> error (e);

            if (pending->owner.stopping || pending->done == nullptr)
                return;

            CallResult r;
            r.ok = reply != nullptr;

            if (error != nullptr)
            {
                Ref<char> name (g_dbus_error_get_remote_error (error.get()));
                r.errorName = name != nullptr ? juce::String::fromUTF8 (name.get()) : juce::String();
                g_dbus_error_strip_remote_error (error.get());
                r.errorMessage = juce::String::fromUTF8 (error->message);
            }

            pending->done (r);
        }

        void post (std::function<void()> fn)
        {
            auto* source = g_idle_source_new();
            g_source_set_priority (source, G_PRIORITY_DEFAULT);
            g_source_set_callback (source,
                                   [] (gpointer f) -> gboolean { (*static_cast<std::function<void()>*> (f))(); return G_SOURCE_REMOVE; },
                                   new std::function<void()> (std::move (fn)),
                                   [] (gpointer f) { delete static_cast<std::function<void()>*> (f); });
            g_source_attach (source, context);
            g_source_unref (source);
        }

        void run()
        {
            g_main_context_push_thread_default (context);
            open();

            while (! stopping)
                g_main_context_iteration (context, true);

            // Cancelled calls still finish, and own their callbacks.
            while (pendingCalls > 0)
                g_main_context_iteration (context, true);

            if (objects != nullptr)
                g_signal_handlers_disconnect_by_data (objects.get(), this);

            objects = nullptr;

            // BlueZ ends our scan when the connection goes; connected devices stay connected.
            if (connection != nullptr)
                g_dbus_connection_close_sync (connection.get(), nullptr, nullptr);

            connection = nullptr;
            g_main_context_pop_thread_default (context);
        }

        void open()
        {
            // A connection of our own: the shared one ends the process if the bus goes away.
            GError* e = nullptr;
            Ref<char> address (busAddress.isNotEmpty() ? g_strdup (busAddress.toRawUTF8())
                                                       : g_dbus_address_get_for_bus_sync (G_BUS_TYPE_SYSTEM, cancellable.get(), &e));

            if (address != nullptr)
                connection.reset (g_dbus_connection_new_for_address_sync (address.get(),
                                      (GDBusConnectionFlags) (G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT
                                                                | G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION),
                                      nullptr, cancellable.get(), &e));

            if (connection != nullptr)
                objects.reset (reinterpret_cast<GDBusObjectManagerClient*> (g_dbus_object_manager_client_new_sync (connection.get(), G_DBUS_OBJECT_MANAGER_CLIENT_FLAGS_DO_NOT_AUTO_START,
                                                                      bluezName, "/", nullptr, nullptr, nullptr, cancellable.get(), &e)));

            Ref<GError> error (e);

            if (objects != nullptr)
            {
                auto changed = G_CALLBACK (+[] (BlueZClient* c) { c->publishSoon(); });
                for (auto* signal : { "object-added", "object-removed", "interface-added", "interface-removed",
                                      "interface-proxy-properties-changed", "notify::name-owner" })
                    g_signal_connect_swapped (objects.get(), signal, changed, this);
            }
            else if (error != nullptr)
            {
                DBG ("BleMidiService: no BlueZ: " << error->message);
            }

            publish();
        }

        void publishSoon()
        {
            if (std::exchange (publishPending, true))
                return;

            auto* source = g_timeout_source_new (publishDelayMs);
            g_source_set_callback (source, [] (gpointer c) -> gboolean { static_cast<BlueZClient*> (c)->publish(); return G_SOURCE_REMOVE; },
                                   this, nullptr);
            g_source_attach (source, context);
            g_source_unref (source);
        }

        void publish()
        {
            publishPending = false;

            if (stopping)
                return;

            auto snapshot = read();
            auto usable = snapshot.problem.isEmpty() ? snapshot.adapterPath : juce::String();

            if (usable != adapterPath)
            {
                // Another adapter, or the same one turned on again: it isn't scanning for us.
                adapterPath = usable;
                isScanning = false;
                applyScanState();
            }

            onSnapshot (std::move (snapshot));
        }

        Snapshot read() const
        {
            Snapshot s;
            Ref<char> owner (objects != nullptr ? g_dbus_object_manager_client_get_name_owner (objects.get()) : nullptr);

            if (owner == nullptr)
            {
                s.problem = "The system's Bluetooth service (BlueZ) isn't running";
                return s;
            }

            auto* list = g_dbus_object_manager_get_objects (G_DBUS_OBJECT_MANAGER (objects.get()));
            bool powered = false;

            // The first adapter that's on, else the first.
            for (auto* l = list; l != nullptr; l = l->next)
            {
                auto* object = G_DBUS_OBJECT (l->data);

                if (Ref<GDBusInterface> adapter { g_dbus_object_get_interface (object, adapterInterface) })
                {
                    auto path = juce::String::fromUTF8 (g_dbus_object_get_object_path (object));
                    auto on = getBool (adapter.get(), "Powered");

                    if (s.adapterPath.isEmpty() || (on && ! powered) || (on == powered && path < s.adapterPath))
                    {
                        s.adapterPath = path;
                        s.adapterAddress = getString (adapter.get(), "Address");
                        s.adapterIsRandom = getString (adapter.get(), "AddressType") == "random";
                        powered = on;
                    }
                }
            }

            if (s.adapterPath.isEmpty())
                s.problem = "This computer has no Bluetooth adapter";
            else if (! powered)
                s.problem = "Bluetooth is turned off";

            for (auto* l = list; l != nullptr; l = l->next)
            {
                auto* object = G_DBUS_OBJECT (l->data);
                auto path = juce::String::fromUTF8 (g_dbus_object_get_object_path (object));

                if (s.adapterPath.isEmpty() || ! path.startsWith (s.adapterPath + "/"))
                    continue;

                Ref<GDBusInterface> device (g_dbus_object_get_interface (object, deviceInterface));

                if (device == nullptr || ! hasMidiService (device.get()))
                    continue;

                DeviceState d;
                d.path = path;
                d.name = getString (device.get(), "Name");    // not Alias: the port is named after this one
                d.address = getString (device.get(), "Address");
                d.randomAddress = getString (device.get(), "AddressType") == "random";
                d.paired = getBool (device.get(), "Paired");
                d.connected = getBool (device.get(), "Connected");

                if (Ref<GVariant> rssi { getProperty (device.get(), "RSSI", G_VARIANT_TYPE_INT16) })
                    d.rssi = g_variant_get_int16 (rssi.get());

                s.devices.push_back (std::move (d));
            }

            g_list_free_full (list, g_object_unref);
            return s;
        }

        void applyScanState()
        {
            if (adapterPath.isEmpty() || wantsScan == isScanning)
                return;

            isScanning = wantsScan;

            if (wantsScan)
            {
                GVariantBuilder filter;
                g_variant_builder_init (&filter, G_VARIANT_TYPE_VARDICT);
                g_variant_builder_add (&filter, "{sv}", "Transport", g_variant_new_string ("le"));
                call (adapterPath, adapterInterface, "SetDiscoveryFilter", g_variant_new ("(a{sv})", &filter), -1, nullptr);
            }

            call (adapterPath, adapterInterface, wantsScan ? "StartDiscovery" : "StopDiscovery", nullptr, -1,
                  [] (const CallResult& r) { juce::ignoreUnused (r); DBG ("BleMidiService: discovery: " << (r.ok ? juce::String ("ok") : r.errorMessage)); });
        }

        const juce::String busAddress;
        const std::function<void (Snapshot)> onSnapshot;

        GMainContext* context;
        Ref<GCancellable> cancellable;
        std::atomic<bool> stopping { false };

        // Only used on the thread.
        Ref<GDBusConnection> connection;
        Ref<GDBusObjectManagerClient> objects;
        juce::String adapterPath;
        int pendingCalls = 0;
        bool publishPending = false, wantsScan = false, isScanning = false;

        std::thread thread;
    };
}

//==============================================================================
class LinuxBleMidiService final : public BleMidiService,
                                  private juce::Timer
{
public:
    explicit LinuxBleMidiService (LinuxBleMidiOptions o)
        : options (std::move (o))
    {
        if (options.openSocket == nullptr)
            options.openSocket = [] (const LinuxBleMidiOptions::Address& a)
            {
                return openAttSocket (a.adapter, a.adapterIsRandom, a.device, a.deviceIsRandom, a.paired);
            };

        if (options.makePort == nullptr)
            options.makePort = createAlsaBleMidiPort;

        client = std::make_unique<BlueZClient> (options.busAddress, [weak = selfRef] (Snapshot s)
        {
            post (weak, [snapshot = std::move (s)] (LinuxBleMidiService& service) { service.handleSnapshot (snapshot); });
        });

        startTimer (250);
    }

    ~LinuxBleMidiService() override
    {
        stopTimer();
        devices.clear();    // closes their connections
        client = nullptr;
    }

    bool isAvailable() const override       { return available; }
    bool isScanning() const override        { return scanning; }

    void startScan() override
    {
        if (scanning)
            return;

        if (unavailableReason.isNotEmpty())
        {
            reportError ({}, unavailableReason);
            return;
        }

        // If BlueZ hasn't answered yet, the scan starts once it has.
        scanning = true;
        applyScanState();
        notifyChanged();
    }

    void stopScan() override
    {
        if (std::exchange (scanning, false))
        {
            applyScanState();
            notifyChanged();
        }
    }

    std::vector<BleMidiDevice> getDevices() const override
    {
        std::vector<BleMidiDevice> result;
        result.reserve (devices.size());

        for (const auto& [id, entry] : devices)
            result.push_back (entry.info);

        return result;
    }

    void connect (const juce::String& deviceId) override
    {
        auto it = devices.find (deviceId);

        if (it == devices.end())
        {
            reportError (deviceId, "Unknown Bluetooth MIDI device");
            return;
        }

        auto& entry = it->second;

        if (entry.info.connected || entry.info.connecting)
            return;

        entry.info.connecting = true;
        entry.retried = false;
        entry.openTime.reset();
        ++entry.attempt;
        applyScanState();

        if (! entry.info.paired)
            callDevice (entry, "Pair", pairTimeoutMs, &LinuxBleMidiService::handlePaired);
        else if (entry.linked)
            takeOver (entry);
        else
            openLink (entry);

        notifyChanged();
    }

    void disconnect (const juce::String& deviceId) override
    {
        if (auto it = devices.find (deviceId); it != devices.end())
        {
            release (it->second);
            notifyChanged();
        }
    }

    void forget (const juce::String& deviceId) override
    {
        if (auto it = devices.find (deviceId); it != devices.end())
        {
            auto path = it->second.path;
            devices.erase (it);
            applyScanState();

            // Disconnects it too.
            client->call (adapterPath, adapterInterface, "RemoveDevice", g_variant_new ("(o)", path.toRawUTF8()), -1, nullptr);
            notifyChanged();
        }
    }

private:
    struct DeviceEntry
    {
        BleMidiDevice info;
        juce::String path, address;
        bool randomAddress = false;
        juce::Time lastSeen;
        bool linked = false;                    ///< BlueZ says it's connected: by BlueZ, or by our link
        std::optional<juce::Time> openTime;     ///< When to open the link, once BlueZ has let the device go
        bool retried = false;
        int attempt = 0;            ///< Answers to calls of earlier attempts and links are ignored
        std::unique_ptr<BleMidiLink> link;
    };

    inline static const juce::String defaultName { "Bluetooth MIDI Device" };
    inline static const juce::String noAnswer { "the device didn't answer. Check that it's on, nearby, and not connected to another computer." };

    template <typename Fn>
    static void post (juce::WeakReference<LinuxBleMidiService> weak, Fn&& fn)
    {
        juce::MessageManager::callAsync ([weak, callback = std::forward<Fn> (fn)]() mutable
        {
            if (auto* s = weak.get())
                callback (*s);
        });
    }

    void notifyChanged()
    {
        if (onDevicesChanged != nullptr)
            onDevicesChanged();
    }

    void reportError (const juce::String& deviceId, const juce::String& message)
    {
        DBG ("BleMidiService: " << message);

        if (onError != nullptr)
            onError (deviceId, message);
    }

    /** Scanning pauses while a device connects: many adapters can't do both well. */
    void applyScanState()
    {
        bool connecting = false;

        for (const auto& [id, entry] : devices)
            connecting = connecting || entry.info.connecting;

        client->setScanning (scanning && ! connecting);
    }

    //==============================================================================
    void callDevice (const DeviceEntry& entry, const char* method, int timeoutMs,
                     void (LinuxBleMidiService::*handler) (DeviceEntry&, const CallResult&))
    {
        client->call (entry.path, deviceInterface, method, nullptr, timeoutMs,
                      [weak = selfRef, id = entry.info.id, attempt = entry.attempt, handler] (const CallResult& result)
        {
            post (weak, [id, attempt, handler, result] (LinuxBleMidiService& s)
            {
                auto it = s.devices.find (id);

                if (it != s.devices.end() && it->second.attempt == attempt && it->second.info.connecting)
                    (s.*handler) (it->second, result);
            });
        });
    }

    void handlePaired (DeviceEntry& entry, const CallResult& result)
    {
        // A device that doesn't do pairing fails its authentication, and may work without.
        if (result.ok || result.errorName.endsWith (".AlreadyExists") || result.errorName.endsWith (".AuthenticationFailed"))
            takeOver (entry);    // pairing leaves BlueZ connected
        else if (result.errorName.endsWith (".AuthenticationCanceled") || result.errorName.endsWith (".AuthenticationRejected"))
            fail (entry, "Pairing was cancelled or refused");
        else
            fail (entry, "Could not pair: " + describe (result));
    }

    /** Has BlueZ drop its connection, then opens ours. */
    void takeOver (DeviceEntry& entry)
    {
        callDevice (entry, "Disconnect", disconnectTimeoutMs, &LinuxBleMidiService::handleReleased);
    }

    void handleReleased (DeviceEntry& entry, const CallResult&)
    {
        // Reconnecting at once can wedge a device (a GO:KEYS); the timer opens the link. If BlueZ
        // couldn't let go, opening it fails and says so.
        entry.openTime = juce::Time::getCurrentTime() + juce::RelativeTime::milliseconds (options.settleMs);
    }

    void openLink (DeviceEntry& entry)
    {
        entry.openTime.reset();
        auto fd = options.openSocket ({ adapterAddress, entry.address, adapterIsRandom, entry.randomAddress, entry.info.paired });

        if (fd < 0)
        {
            handleClosed (entry, "Could not connect", errno);
            return;
        }

        auto toService = [weak = selfRef, id = entry.info.id, attempt = entry.attempt] (auto&& fn)
        {
            post (weak, [id, attempt, fn] (LinuxBleMidiService& s)
            {
                if (auto it = s.devices.find (id); it != s.devices.end() && it->second.attempt == attempt)
                    fn (s, it->second);
            });
        };

        BleMidiLink::Callbacks callbacks;
        callbacks.makePort = [makePort = options.makePort, name = entry.info.name] { return makePort (name); };
        callbacks.onReady = [toService] { toService ([] (LinuxBleMidiService& s, DeviceEntry& e) { s.handleReady (e); }); };
        callbacks.onClosed = [toService] (const juce::String& reason, int error)
        {
            toService ([reason, error] (LinuxBleMidiService& s, DeviceEntry& e) { s.handleClosed (e, reason, error); });
        };

        entry.link = std::make_unique<BleMidiLink> (fd, std::move (callbacks));
    }

    void handleReady (DeviceEntry& entry)
    {
        entry.info.connecting = false;
        entry.info.connected = true;
        applyScanState();
        notifyChanged();
    }

    void handleClosed (DeviceEntry& entry, const juce::String& reason, int error)
    {
        entry.link = nullptr;

        if (! entry.info.connecting)
        {
            // Out of range or turned off. BluetoothMidiManager looks for it again.
            DBG ("BleMidiService: " << entry.info.name << ": " << reason << ", " << std::strerror (error));
            entry.info.connected = false;
            entry.lastSeen = juce::Time::getCurrentTime();
            ++entry.attempt;
            notifyChanged();
            return;
        }

        if (error == EBUSY && ! std::exchange (entry.retried, true))
        {
            // BlueZ connected to it just before us.
            takeOver (entry);
            return;
        }

        fail (entry, describe (reason, error, entry.info.paired));
    }

    static juce::String describe (const juce::String& reason, int error, bool paired)
    {
        switch (error)
        {
            case 0:             return reason;
            case ETIMEDOUT:
            case EHOSTDOWN:
            case EHOSTUNREACH:  return reason + ": " + noAnswer;
            case EBUSY:         return reason + ": the system's Bluetooth service is using the device. "
                                                "Disconnect it in this computer's Bluetooth settings, then try again.";
            default:            break;
        }

        return reason + " (" + juce::String::fromUTF8 (std::strerror (error)) + ")."
                + (paired ? " If the device has been paired with another computer since, click Forget, then scan and connect again." : "");
    }

    static juce::String describe (const CallResult& result)
    {
        if (result.errorName.endsWith (".UnknownObject") || result.errorName.endsWith (".NoReply")
            || result.errorName.endsWith (".ConnectionAttemptFailed") || result.errorName.isEmpty()
            || result.errorMessage.contains ("abort-by-local") || result.errorMessage.containsIgnoreCase ("page-timeout"))
            return noAnswer;

        return result.errorMessage;
    }

    void fail (DeviceEntry& entry, const juce::String& message)
    {
        auto id = entry.info.id;
        release (entry);
        notifyChanged();
        reportError (id, message);
    }

    void release (DeviceEntry& entry)
    {
        entry.info.connecting = entry.info.connected = false;
        entry.openTime.reset();
        entry.link = nullptr;
        ++entry.attempt;
        applyScanState();

        // Also keeps BlueZ from reconnecting a paired device by itself.
        client->call (entry.path, deviceInterface, "Disconnect", nullptr, -1, nullptr);
    }

    //==============================================================================
    void handleSnapshot (const Snapshot& snapshot)
    {
        auto wasAvailable = std::exchange (available, snapshot.problem.isEmpty());
        unavailableReason = snapshot.problem;
        adapterPath = snapshot.adapterPath;
        adapterAddress = snapshot.adapterAddress;
        adapterIsRandom = snapshot.adapterIsRandom;
        bool stoppedScan = ! available && std::exchange (scanning, false);

        auto now = juce::Time::getCurrentTime();
        bool changed = wasAvailable != available || stoppedScan;

        for (auto& [id, entry] : devices)
            entry.linked = false;

        for (const auto& d : snapshot.devices)
        {
            // BlueZ's path holds the address, and stays the same when pairing reveals the
            // device's real address instead of a random one.
            auto id = d.path.fromLastOccurrenceOf ("/dev_", false, false).replaceCharacter ('_', ':');
            auto known = devices.find (id);

            // Devices from an earlier scan that BlueZ still remembers aren't here any more.
            if (known == devices.end() && ! d.paired && ! d.connected && ! d.rssi.has_value())
                continue;

            bool isNew = known == devices.end();
            auto& entry = devices[id];
            auto before = entry.info;
            entry.info.id = id;
            entry.path = d.path;
            entry.address = d.address;
            entry.randomAddress = d.randomAddress;
            entry.linked = d.connected;
            entry.info.paired = d.paired;

            if (d.name.isNotEmpty())
                entry.info.name = d.name;
            else if (entry.info.name.isEmpty())
                entry.info.name = defaultName;

            if (d.rssi.has_value())
                entry.info.rssi = *d.rssi;

            if (d.rssi.has_value() || d.connected || isNew)
                entry.lastSeen = now;

            changed = changed || before.id != id || before.name != entry.info.name
                        || before.rssi != entry.info.rssi || before.paired != entry.info.paired;
        }

        // Devices BlueZ no longer lists (removed in the system's settings, or not seen for a while).
        for (auto it = devices.begin(); it != devices.end();)
        {
            bool listed = std::any_of (snapshot.devices.begin(), snapshot.devices.end(),
                                       [&] (const DeviceState& d) { return d.path == it->second.path; });

            if (! listed && ! it->second.info.connecting && ! it->second.info.connected)
            {
                it = devices.erase (it);
                changed = true;
                continue;
            }

            ++it;
        }

        if (changed)
            notifyChanged();

        if (stoppedScan)
            reportError ({}, unavailableReason);
    }

    void timerCallback() override
    {
        auto now = juce::Time::getCurrentTime();
        std::vector<juce::String> toOpen;
        bool changed = false;

        for (auto it = devices.begin(); it != devices.end();)
        {
            auto& entry = it->second;

            if (entry.openTime.has_value() && now >= *entry.openTime)
                toOpen.push_back (it->first);

            // Forget devices that have stopped advertising, unless they're paired.
            if (! entry.info.paired && ! entry.info.connecting && ! entry.info.connected && ! entry.linked
                && (now - entry.lastSeen).inMilliseconds() > staleDeviceTimeoutMs)
            {
                it = devices.erase (it);
                changed = true;
            }
            else
            {
                ++it;
            }
        }

        if (changed)
            notifyChanged();

        for (const auto& id : toOpen)
            if (auto it = devices.find (id); it != devices.end() && it->second.info.connecting)
                openLink (it->second);
    }

    //==============================================================================
    LinuxBleMidiOptions options;
    std::map<juce::String, DeviceEntry> devices;
    bool available = false, scanning = false;
    juce::String unavailableReason, adapterPath, adapterAddress;
    bool adapterIsRandom = false;

    JUCE_DECLARE_WEAK_REFERENCEABLE (LinuxBleMidiService)

    // Created on the message thread; copies of it are handed to the D-Bus thread.
    juce::WeakReference<LinuxBleMidiService> selfRef { this };

    std::unique_ptr<BlueZClient> client;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (LinuxBleMidiService)
};

std::unique_ptr<BleMidiService> createLinuxBleMidiService (LinuxBleMidiOptions options)
{
    return std::make_unique<LinuxBleMidiService> (std::move (options));
}

} // namespace purrlude
