#include "mpc_plugin.h"
#include <cassert>
#include <cstdio>
#include <cstring>

// Use a synthetic channel count to exercise the eight-byte VST short label.
struct PinProbe : mpc::Plugin
{
    using Plugin::Plugin;
    void process(mpc::ProcessContext&) override {}
};

int main()
{
    mpc::PluginInfo info;
    info.numOutputs = 10000;
    auto* effect = mpc::detail::createEffect(new PinProbe(info), nullptr);
    assert(effect);
    VstPinProperties pin{};
    auto query = [&](int opcode, int index) {
        return effect->dispatcher(effect, opcode, index, 0, &pin, 0);
    };

    assert(!query(effGetInputProperties, -1));
    assert(query(effGetInputProperties, 0));
    assert(std::strcmp(pin.label, "In 1") == 0 && std::strcmp(pin.shortLabel, "In1") == 0);
    assert(query(effGetOutputProperties, 1));
    assert(std::strcmp(pin.label, "Out 2") == 0 && std::strcmp(pin.shortLabel, "Out2") == 0);
    assert(query(effGetOutputProperties, 9998));
    assert(std::strcmp(pin.shortLabel, "Out9999") == 0);
    assert(query(effGetOutputProperties, 9999));
    assert(std::strcmp(pin.label, "Out 10000") == 0 && pin.shortLabel[0] == '\0');
    assert(!query(effGetOutputProperties, 10000));
    effect->dispatcher(effect, effClose, 0, 0, nullptr, 0);
    std::puts("PASS: VST pin labels and short-label capacity");
}
