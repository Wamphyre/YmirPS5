#include <catch2/catch_test_macros.hpp>

#include <ymir/hw/sh2/sh2_frt.hpp>

TEST_CASE("SH-2 FRT retains ticks past a compare-A reset", "[sh2][frt]") {
    ymir::sh2::FreeRunningTimer timer;
    timer.FTCSR.CCLRA = true;
    timer.OCRA = 9;
    timer.AdvanceTo(8 * 7);
    REQUIRE(timer.FRC == 7);
    timer.AdvanceTo(8 * 14);
    REQUIRE(timer.FTCSR.OCFA);
    REQUIRE(timer.FRC == 4);
}
