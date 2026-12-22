// No system bus, hardware, audio decoder or real device identities required.
#include "bt_adapter.h"
#include <cassert>
#include <cstdio>

namespace bts {

static const std::string controller = "/org/bluez/hci12";
static const std::string other = "/org/bluez/hci1";
static const std::string midi = controller + "/dev_midi";
static const std::string phone = controller + "/dev_phone";
static const std::string transport = phone + "/sep1/fd1";

struct FakeBluezBus : DBusClient
{
    bool available = true, connected = false, present = true;
    bool powered = true, pairable = false, discoverable = false, midiConnected = false;
    bool agent = false, accepted = false;
    int endpoints = 0;
    std::string fail;
    std::vector<std::string> writes;

    bool connectSystemBus() { connected = available; return connected; }
    bool isConnected() const { return connected; }
    void disconnect() { connected = false; }
    bool addMatch(const std::string&, const Handler&) { return true; }

    DBusMessage objects() const
    {
        DBusWriter w;
        auto objects = w.beginArray(8);
        auto object = [&](const std::string& path, auto interfaces) {
            w.align(8);
            w.writeObjPath(path);
            auto dict = w.beginArray(8);
            interfaces();
            w.endArray(dict);
        };
        auto iface = [&](const char* name, auto props) {
            w.align(8);
            w.writeString(name);
            auto dict = w.beginArray(8);
            props();
            w.endArray(dict);
        };
        if (present)
        {
            // An unrelated powered adapter without Media1, a MIDI device
            // and someone else's pending transport all precede our adapter.
            object(other, [&] {
                iface("org.bluez.Adapter1", [&] { w.writeDictBool("Powered", true); });
            });
            object(midi, [&] {
                iface("org.bluez.Device1", [&] {
                    w.writeDictBool("Paired", true);
                    w.writeDictBool("Connected", midiConnected);
                });
            });
            object(controller + "/dev_other/sep9/fd9", [&] {
                iface("org.bluez.MediaTransport1", [&] { w.writeDictString("State", "pending"); });
            });
            object(controller, [&] {
                iface("org.bluez.Media1", [] {});
                iface("org.bluez.Adapter1", [&] {
                    w.writeDictString("Alias", "Studio");
                    w.writeDictBool("Powered", powered);
                    w.writeDictBool("Pairable", pairable);
                    w.writeDictBool("Discoverable", discoverable);
                    w.writeDictU32("DiscoverableTimeout", 90);
                    w.writeDictU32("PairableTimeout", 120);
                });
            });
        }
        w.endArray(objects);
        DBusMessage m;
        m.sender = ":1.12";
        m.body = std::move(w.buf);
        return m;
    }

    bool call(const std::string&, const std::string& path, const std::string& iface,
              const std::string& member, const std::string&, const std::vector<uint8_t>& body,
              DBusMessage& reply, int, const Handler& incoming)
    {
        assert(connected);
        if (member == "GetManagedObjects") { reply = objects(); return true; }
        if (member == fail) return false;
        if (member == "RegisterAgent") { agent = true; return true; }
        if (member == "RequestDefaultAgent") return agent;
        if (member == "UnregisterAgent") { agent = false; return true; }
        assert(path == controller);
        if (member == "RegisterEndpoint") { ++endpoints; return true; }
        if (member == "UnregisterEndpoint") { --endpoints; return true; }
        assert(iface == "org.freedesktop.DBus.Properties" && member == "Set");
        DBusReader r(body.data(), body.size());
        assert(r.readString() == "org.bluez.Adapter1");
        const auto key = r.readString();
        assert(r.readSignature() == "b");
        bool value = r.readBool();
        assert(r.ok());
        if (key == fail) return false;
        if (key == "Powered")
        {
            // BlueZ can emit an unrelated delta before Set returns.
            DBusMessage m;
            m.type = kDBusTypeSignal;
            m.sender = ":1.12";
            m.path = controller;
            m.interfaceName = "org.freedesktop.DBus.Properties";
            m.member = "PropertiesChanged";
            DBusWriter w;
            w.writeString("org.bluez.Adapter1");
            auto props = w.beginArray(8);
            w.writeDictString("Alias", "Studio");
            w.endArray(props);
            w.endArray(w.beginArray(4));
            m.body = w.buf;
            incoming(m);
            powered = value;
        }
        else if (key == "Discoverable") discoverable = value;
        else if (key == "Pairable") pairable = value;
        else assert(false);
        writes.push_back(key + (value ? "+" : "-"));
        return true;
    }

    bool sendMethodReturn(const std::string&, uint32_t, const std::string&, const std::vector<uint8_t>&)
    {
        accepted = true;
        return true;
    }
    bool sendError(const std::string&, uint32_t, const std::string&)
    {
        accepted = false;
        return true;
    }
    uint32_t sendMethodCall(const std::string&, const std::string&, const std::string&,
                            const std::string&, const std::string&, const std::vector<uint8_t>&, bool)
    {
        assert(false && "unexpected fire-and-forget call, e.g. Trusted or AVRCP");
        return 0;
    }
};

} // namespace bts

#define BTS_TEST_BLUEZ
#include "bt_a2dp.h"

// These tests call setup, signal dispatch and teardown directly, never start().
extern "C" void sbc_reset(sbc_t*) {}

namespace bts {

struct BtWorkerTest
{
    BluetoothA2dpSink sink;
    FakeBluezBus& bus = sink.dbus_;

    void signal(const std::string& iface, const std::string& member, DBusWriter& w)
    {
        DBusMessage m;
        m.type = kDBusTypeSignal;
        m.sender = ":1.12";
        m.path = controller;
        m.interfaceName = iface;
        m.member = member;
        m.body = w.buf;
        sink.handleDBusMessage(m);
    }

    void discoverability(bool on)
    {
        bus.discoverable = on;
        DBusWriter w;
        w.writeString("org.bluez.Adapter1");
        auto props = w.beginArray(8);
        w.writeDictBool("Discoverable", on);
        w.endArray(props);
        w.endArray(w.beginArray(4));
        signal("org.freedesktop.DBus.Properties", "PropertiesChanged", w);
    }

    void pair()
    {
        sink.setPairMode(true);
        assert(sink.pairRequested());
        sink.beginPairing();
        sink.syncAtomicsAndDisplay();
    }

    bool authorize(const std::string& device, const char* uuid)
    {
        DBusMessage m;
        m.type = kDBusTypeMethodCall;
        m.path = sink.agentPath_;
        m.sender = ":1.12";
        m.interfaceName = "org.bluez.Agent1";
        m.member = "AuthorizeService";
        DBusWriter w;
        w.writeObjPath(device);
        w.writeString(uuid);
        m.body = w.buf;
        sink.handleDBusMessage(m);
        return bus.accepted;
    }

    void absentAndOff()
    {
        bus.available = false;
        assert(!sink.setupBluez(false));
        sink.teardownBluez();
        sink.syncAtomicsAndDisplay();
        assert(sink.statusText() == "NO BLUETOOTH ON THIS MPC");
        bus.available = true;
        bus.present = false;
        assert(!sink.setupBluez(false));
        sink.teardownBluez();
        sink.syncAtomicsAndDisplay();
        assert(sink.statusText() == "NO BLUETOOTH ON THIS MPC" && bus.writes.empty());
        bus.present = true;
        bus.powered = false;
        assert(sink.setupBluez(false));
        sink.setPairMode(true);
        sink.syncAtomicsAndDisplay();
        assert(sink.statusText() == "BLUETOOTH OFF");
        assert(sink.trackArtist() == "TAP BLUETOOTH TO ENABLE");
        assert(!sink.pairRequested() && sink.takePowerOffNotice() && bus.writes.empty());
        assert(!bus.agent && !bus.endpoints && !bus.powered);
        sink.teardownBluez();

        assert(sink.setupBluez(true));
        assert(bus.powered && bus.endpoints == 3 && !bus.agent);
        pair();
        assert(sink.btState() == 1 && sink.statusText() == "Pair:Studio");
        sink.setPairMode(false);
        sink.endPairing();
        assert(!bus.powered && !bus.agent && sink.takePowerOffNotice());
        sink.teardownBluez();
        assert((bus.writes == std::vector<std::string>{
            "Powered+", "Pairable+", "Discoverable+", "Discoverable-", "Pairable-", "Powered-"}));
    }

    void coexistence()
    {
        bus.midiConnected = true;
        bus.pairable = true;
        auto objects = bus.objects();
        assert(!btFindAdapter(objects, other).media && !btFindAdapter(objects, other).inUse);
        assert(btFindAdapter(objects).inUse && btFindAdapter(objects).discoverableTimeout == 90);
        assert(btFindAdapter(objects, "/org/bluez/missing").path.empty());
        objects.body.pop_back();
        assert(btFindAdapter(objects).path.empty());
        assert(sink.setupBluez(false));
        sink.syncAtomicsAndDisplay();
        assert(!sink.isConnected() && sink.statusText() == "Ready");
        assert(sink.pendingActions_.empty() && sink.arb_.targetTransport().empty());
        assert(bus.writes.empty() && !bus.agent);
        const char* audio = "0000110b-0000-1000-8000-00805f9b34fb";
        assert(!authorize(phone, audio));
        pair();
        assert(bus.agent && authorize(phone, audio));
        assert(!authorize(other + "/dev_other", audio));
        assert(!authorize(midi, "03b80e5a-ede8-4b33-a751-6ce34ec4c700"));
        assert((bus.writes == std::vector<std::string>{"Discoverable+"}));

        DBusWriter w;
        w.writeObjPath(transport);
        auto props = w.beginArray(8);
        w.writeDictString("State", "pending");
        w.endArray(props);
        DBusMessage m;
        m.sender = ":1.12";
        m.type = kDBusTypeMethodCall;
        m.path = sink.endpointPath_;
        m.interfaceName = "org.bluez.MediaEndpoint1";
        m.member = "SetConfiguration";
        m.body = w.buf;
        sink.handleDBusMessage(m);
        assert(sink.isConnected() && sink.arb_.connectedCount() == 1);
        assert(sink.arb_.targetTransport() == transport);
        sink.setPairMode(false);
        assert(!authorize(phone, audio)); // even before the worker unregisters
        sink.endPairing();
        assert(!bus.agent && bus.pairable && !bus.discoverable && bus.midiConnected);
        sink.teardownBluez();
        assert(bus.endpoints == 0 && bus.powered && bus.pairable);
        assert((bus.writes == std::vector<std::string>{"Discoverable+", "Discoverable-"}));
    }

    void externalChanges()
    {
        bus.powered = false;
        assert(sink.setupBluez(true));
        pair();
        discoverability(false);
        assert(!sink.pairRequested());
        discoverability(true); // another app reopened it; no longer ours
        bus.midiConnected = true;
        sink.endPairing();
        assert(!bus.agent && bus.discoverable && !bus.pairable && bus.powered);
        sink.teardownBluez();
        assert(bus.powered && bus.discoverable && bus.endpoints == 0);
        assert((bus.writes == std::vector<std::string>{
            "Powered+", "Pairable+", "Discoverable+", "Pairable-"}));
    }

    void closeWhilePairing()
    {
        bus.powered = false;
        assert(sink.setupBluez(true));
        // Pair Mode must use current settings, not stale values from startup.
        bus.discoverable = true;
        pair();
        sink.teardownBluez();
        assert(!bus.agent && !bus.endpoints && !bus.powered && bus.discoverable);
        assert((bus.writes == std::vector<std::string>{
            "Powered+", "Pairable+", "Pairable-", "Powered-"}));
    }

    void externalPowerOff()
    {
        bus.powered = false;
        assert(sink.setupBluez(true));
        pair();
        bus.powered = false;
        DBusWriter w;
        w.writeString("org.bluez.Adapter1");
        auto props = w.beginArray(8);
        w.writeDictBool("Powered", false);
        w.endArray(props);
        w.endArray(w.beginArray(4));
        signal("org.freedesktop.DBus.Properties", "PropertiesChanged", w);
        assert(sink.restartRequested_);
        bus.powered = true; // power now belongs to the user
        sink.teardownBluez();
        assert(bus.powered && !bus.agent && !bus.discoverable && !bus.pairable);
        assert((bus.writes == std::vector<std::string>{
            "Powered+", "Pairable+", "Discoverable+", "Discoverable-", "Pairable-"}));
    }

    void failureAndRemoval()
    {
        assert(sink.setupBluez(false));
        bus.fail = "RequestDefaultAgent";
        pair();
        assert(!bus.agent && !sink.pairRequested() && bus.writes.empty());
        bus.fail = "Discoverable";
        pair();
        assert(!bus.agent && !bus.pairable && !sink.pairRequested());
        assert((bus.writes == std::vector<std::string>{"Pairable+", "Pairable-"}));
        bus.fail.clear();
        pair();
        assert(bus.agent && bus.discoverable);
        DBusWriter w;
        w.writeObjPath(controller);
        auto interfaces = w.beginArray(4);
        w.writeString("org.bluez.Adapter1");
        w.endArray(interfaces);
        signal("org.freedesktop.DBus.ObjectManager", "InterfacesRemoved", w);
        assert(sink.restartRequested_ && sink.adapterGone_);
        const auto before = bus.writes;
        sink.teardownBluez();
        assert(!bus.agent && !sink.pairRequested() && bus.writes == before);
        // The old path might now identify a different radio.
        assert(sink.setupBluez(false));
        sink.teardownBluez();
        assert(bus.writes == before);
    }
};

} // namespace bts

int main()
{
    bts::BtConsent consent;
    consent.listen(true); // startup and project recall are passive
    consent.button(true); // host echo, no edge
    assert(!consent.takePowerRequest() && !consent.pairing());
    consent.button(false);
    consent.button(true);
    assert(consent.takePowerRequest() && !consent.takePowerRequest());
    consent.ready(true);
    consent.requestPair(true);
    consent.cancel();
    consent.ready(true);
    assert(!consent.pairing());

    bts::BtWorkerTest{}.absentAndOff();
    bts::BtWorkerTest{}.coexistence();
    bts::BtWorkerTest{}.externalChanges();
    bts::BtWorkerTest{}.closeWhilePairing();
    bts::BtWorkerTest{}.externalPowerOff();
    bts::BtWorkerTest{}.failureAndRemoval();
    std::puts("[PASS] Bluetooth discovery, explicit power and pairing, restore, MIDI coexistence");
}
