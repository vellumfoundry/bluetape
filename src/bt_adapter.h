// BlueZ discovery and consent policy. No sockets or host callbacks in this layer.
#ifndef BT_SAMPLER_BT_ADAPTER_H
#define BT_SAMPLER_BT_ADAPTER_H

#include "dbus_client.h"
#include <atomic>
#include <map>
#include <optional>
#include <string>

namespace bts {

// The host restores switches from saved projects. Only a live OFF -> ON
// transition can grant permission, and only for the current connection attempt.
class BtConsent
{
public:
    void listen(bool on)
    {
        powerOnce_.store(false);
        if (!on) ready(false);
        listening_.store(on);
    }

    void button(bool on)
    {
        if (!on) listen(false);
        else if (!listening())
        {
            powerOnce_.store(true);
            listening_.store(true);
        }
    }

    bool listening() const { return listening_.load(); }
    bool takePowerRequest() { return powerOnce_.exchange(false) && listening(); }
    bool pairing() const { return pair_.load() && listening(); }
    void requestPair(bool on) { pair_.store(on && listening() && ready_.load()); }
    void ready(bool available)
    {
        ready_.store(available);
        if (!available) pair_.store(false);
    }
    void cancel()
    {
        ready(false);
        powerOnce_.store(false);
    }

private:
    std::atomic<bool> listening_{true}, powerOnce_{false}, pair_{false}, ready_{false};
};

inline bool btChildOf(const std::string& path, const std::string& parent)
{
    return !parent.empty() && path.size() > parent.size() && path[parent.size()] == '/'
        && path.compare(0, parent.size(), parent) == 0;
}

struct BtAdapterSnapshot
{
    std::string path, alias;
    bool media = false;
    bool inUse = false;
    std::optional<bool> powered, discoverable, pairable;
    std::optional<uint32_t> discoverableTimeout;

    bool readProperty(const std::string& key, const std::string& sig, DBusReader& r)
    {
        if (key == "Powered" && sig == "b") powered = r.readBool();
        else if (key == "Discoverable" && sig == "b") discoverable = r.readBool();
        else if (key == "Pairable" && sig == "b") pairable = r.readBool();
        else if (key == "DiscoverableTimeout" && sig == "u") discoverableTimeout = r.readU32();
        else if (key == "Alias" && sig == "s") alias = r.readString();
        else return false;
        return true;
    }

    bool applyPropertiesChanged(DBusReader& r)
    {
        const auto props = r.beginArray(8);
        while (r.ok() && r.pos() < props && r.align(8) && r.pos() < props)
        {
            const auto key = r.readString();
            const auto sig = r.readSignature();
            if (!readProperty(key, sig, r)) r.skipType(sig);
        }
        const auto invalidated = r.beginArray(4);
        while (r.ok() && r.pos() < invalidated)
        {
            auto key = r.readString();
            if (key == "Powered") powered.reset();
            else if (key == "Pairable") pairable.reset();
            else if (key == "Discoverable") discoverable.reset();
            else if (key == "DiscoverableTimeout") discoverableTimeout.reset();
        }
        return r.ok();
    }
};

// GetManagedObjects returns unordered dictionaries. Never combine Adapter1 on
// one object with Media1 on another. A refresh must find the same adapter.
inline BtAdapterSnapshot btFindAdapter(const DBusMessage& msg, const std::string& required = {})
{
    DBusReader r(msg.body.data(), msg.body.size(), msg.bigEndian);
    std::map<std::string, BtAdapterSnapshot> adapters;
    std::vector<std::string> inUse;
    const size_t objects = r.beginArray(8);
    while (r.ok() && r.pos() < objects && r.align(8) && r.pos() < objects)
    {
        const auto path = r.readString();
        const size_t interfaces = r.beginArray(8);
        while (r.ok() && r.pos() < interfaces && r.align(8) && r.pos() < interfaces)
        {
            const auto iface = r.readString();
            const bool adapter = iface == "org.bluez.Adapter1";
            const bool device = iface == "org.bluez.Device1";
            if (adapter) adapters[path].path = path;
            if (iface == "org.bluez.Media1") adapters[path].media = true;
            if (!adapter && !device)
            {
                r.skipType("a{sv}");
                continue;
            }
            std::optional<bool> connected;
            const size_t props = r.beginArray(8);
            while (r.ok() && r.pos() < props && r.align(8) && r.pos() < props)
            {
                const auto key = r.readString();
                const auto sig = r.readSignature();
                if (adapter && adapters[path].readProperty(key, sig, r)) continue;
                if (device && key == "Connected" && sig == "b") connected = r.readBool();
                else r.skipType(sig);
            }
            // Never power down a controller with a live or unknown connection.
            if (device && connected.value_or(true)) inUse.push_back(path);
        }
    }
    if (!r.ok() || r.pos() != objects) return {};

    BtAdapterSnapshot best;
    int bestScore = -1;
    for (const auto& item : adapters)
    {
        const auto& a = item.second;
        if (a.path.empty() || (!required.empty() && a.path != required)) continue;
        const int score = (a.media ? 4 : 0) + (a.powered ? 1 : 0) + (a.powered.value_or(false) ? 1 : 0);
        if (score > bestScore) { bestScore = score; best = a; }
    }
    for (const auto& dev : inUse)
        if (btChildOf(dev, best.path)) best.inUse = true;
    return best;
}

// Only ever borrow false -> true. Never write an unknown property, an alias,
// a timeout, or a device's Trusted flag. Respect BlueZ's own discovery expiry.
class BtAdapterLease
{
public:
    BtAdapterSnapshot current;

    void observe(const BtAdapterSnapshot& next)
    {
        if (next.path != current.path)
            power_ = discoverable_ = pairable_ = false;
        if (!next.powered.value_or(false)) power_ = false;
        if (!next.discoverable.value_or(false)) discoverable_ = false;
        if (!next.pairable.value_or(false)) pairable_ = false;
        current = next;
    }

    bool changed() const { return power_ || discoverable_ || pairable_; }
    bool powered() const { return current.powered.value_or(false); }
    bool visible() const
    {
        return powered() && current.discoverable.value_or(false) && current.pairable.value_or(false);
    }

    template<class Set>
    bool powerOn(Set set)
    {
        return borrow("Powered", current.powered, power_, set);
    }

    template<class Set>
    bool startPairing(Set set)
    {
        if (!powered() || !current.pairable || !current.discoverable) return false;
        return borrow("Pairable", current.pairable, pairable_, set)
            && powered() && borrow("Discoverable", current.discoverable, discoverable_, set)
            && visible();
    }

    // Call observe() with a fresh snapshot before restoring. A PropertiesChanged
    // away from our value relinquishes ownership even if it later changes back.
    template<class Set>
    bool restore(Set set)
    {
        bool ok = giveBack("Discoverable", current.discoverable, discoverable_, set);
        if (!giveBack("Pairable", current.pairable, pairable_, set)) ok = false;
        if (!current.inUse && !giveBack("Powered", current.powered, power_, set)) ok = false;
        return ok;
    }

private:
    bool power_ = false, discoverable_ = false, pairable_ = false;

    template<class Set>
    static bool borrow(const char* key, std::optional<bool>& value, bool& ours, Set& set)
    {
        if (!value || *value) return value.value_or(false);
        // Set may dispatch unrelated PropertiesChanged before its reply.
        // Merge those deltas against our intended value, not the prior false.
        value = true;
        ours = true;
        if (!set(key, true))
        {
            if (ours) value = false;
            ours = false;
            return false;
        }
        return ours;
    }

    template<class Set>
    static bool giveBack(const char* key, std::optional<bool>& value, bool& ours, Set& set)
    {
        if (!ours || !value.value_or(false)) return true;
        if (!set(key, false)) return false;
        if (ours) value = false;
        ours = false;
        return true;
    }
};

inline bool btAudioService(const std::string& uuid)
{
    return uuid == "0000110a-0000-1000-8000-00805f9b34fb"  // Audio Source
        || uuid == "0000110b-0000-1000-8000-00805f9b34fb"  // Audio Sink
        || uuid == "0000110c-0000-1000-8000-00805f9b34fb"  // AVRCP Target
        || uuid == "0000110e-0000-1000-8000-00805f9b34fb"  // AVRCP
        || uuid == "0000110f-0000-1000-8000-00805f9b34fb"; // AVRCP Controller
}

} // namespace bts

#endif // BT_SAMPLER_BT_ADAPTER_H
