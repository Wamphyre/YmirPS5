#include <catch2/catch_test_macros.hpp>

#include <ymir/hw/vdp/vdp.hpp>

#include <memory>

using namespace ymir;

TEST_CASE("VDP1 command fetches consume 16 cycles at the system clock", "[vdp1][timing]") {
    core::Scheduler scheduler;
    core::Configuration config;
    auto bus = std::make_unique<sys::SH2Bus>();
    auto video = std::make_unique<vdp::VDP>(scheduler, config);
    unsigned drawEnds = 0;
    video->MapCallbacks({}, {}, {&drawEnds, [](void *ctx) { ++*static_cast<unsigned *>(ctx); }}, {}, {});
    video->MapMemory(*bus);

    // Skip two commands to isolate fetch costs, then signal draw end.
    bus->Write<uint16>(0x5C00000, 0x4000);
    bus->Write<uint16>(0x5C00020, 0x4000);
    bus->Write<uint16>(0x5C00040, 0x8000);
    bus->Write<uint16>(0x5D00004, 1); // PTMR, draw immediately

    SECTION("One continuous budget") {
        video->Advance(32);
    }
    SECTION("Split budget across command boundaries") {
        for (unsigned i = 0; i < 32; ++i) {
            video->Advance(1);
        }
    }
    SECTION("VRAM stall and outstanding fetch cycles survive a save state") {
        video->SetStallVDP1OnVRAMWrites(true);
        video->Advance(5);
        bus->Write<uint16>(0x5C00100, 1);
        auto state = std::make_unique<savestate::VDPSaveState>();
        video->SaveState(*state);
        REQUIRE(state->vdp1State.spilloverCycles == 11);
        REQUIRE(state->vdp1State.timingPenalty == 22);
        video->Advance(30);
        video->LoadState(*state);
        video->Advance(22 + 11 + 16);
    }

    REQUIRE(drawEnds == 0);
    video->Advance(1);
    REQUIRE(drawEnds == 1);
    video->Advance(64);
    REQUIRE(drawEnds == 1);
}
