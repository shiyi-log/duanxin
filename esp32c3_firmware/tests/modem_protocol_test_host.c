#include "modem_protocol.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static void test_phone_normalization(void)
{
    assert(modem_phone_equal("+8613800138000", "13800138000"));
    assert(modem_phone_equal("00861380-013-8000", "+8613800138000"));
    assert(modem_phone_equal("(138) 0013 8000", "13800138000"));
    assert(!modem_phone_equal("+12025550123", "50123"));
    assert(!modem_phone_equal("+8613800138000", "800138000"));
}

static void test_ucs2_sms_command_decode(void)
{
    const char *pdu = "00000D91683108108300F000086211223344550012"
                      "0053004D0053003A00720065007300650074";
    modem_sms_t sms = {0};
    assert(modem_decode_deliver_pdu(pdu, &sms));
    assert(strcmp(sms.sender, "+8613800138000") == 0);
    assert(strcmp(sms.body, "SMS:reset") == 0);
    assert(!modem_decode_deliver_pdu("xyz", &sms));
}

static void test_submit_pdu_and_limits(void)
{
    char pdu[400];
    unsigned tpdu_octets = 0;
    assert(modem_encode_submit_pdu("+8613800138000", "Device reboot requested.",
                                   pdu, sizeof(pdu), &tpdu_octets));
    assert(strncmp(pdu, "0001000D91", 10) == 0);
    assert(tpdu_octets > 0);

    const uint64_t started = 1700000000;
    modem_sms_limiter_t boot_window = {0};
    for (unsigned i = 0; i < 3; ++i)
        assert(modem_sms_reserve(&boot_window, started + i * 60, i * 60));
    assert(!modem_sms_reserve(&boot_window, started + 180, 180));
    assert(!modem_sms_reserve(&boot_window, started + 599, 599));
    assert(modem_sms_reserve(&boot_window, started + 600, 600));

    /* A new boot gets its own first-ten-minute allowance, but not a fresh hour. */
    modem_sms_limiter_t after_reboot = boot_window;
    for (unsigned i = 0; i < 3; ++i)
        assert(modem_sms_reserve(&after_reboot, started + 660 + i * 60, i * 60));
    assert(!modem_sms_reserve(&after_reboot, started + 840, 180));
    for (unsigned i = 0; i < 3; ++i)
        assert(modem_sms_reserve(&after_reboot, started + 1260 + i, 600 + i));
    assert(after_reboot.count == 10);
    assert(!modem_sms_reserve(&after_reboot, started + 1263, 603));

    modem_sms_limiter_t hourly = {0};
    for (unsigned i = 0; i < 10; ++i)
        assert(modem_sms_reserve(&hourly, started + 1000 + i, 601 + i));
    assert(!modem_sms_reserve(&hourly, started + 1010, 611));
    assert(modem_sms_reserve(&hourly, started + 4600, 4201));
    assert(hourly.count == 10); /* Exactly the oldest entry expires at 3600s. */

    modem_sms_limiter_t rolled_back = hourly;
    assert(!modem_sms_reserve(&rolled_back, started + 4599, 4200));
    assert(memcmp(&rolled_back, &hourly, sizeof(hourly)) == 0);
    assert(!modem_sms_reserve(NULL, started, 0));
    assert(!modem_sms_reserve(&hourly, 1, 2));
}

static bool decode_with_udh(const char *udh, modem_sms_t *sms)
{
    char pdu[512];
    unsigned length = (unsigned)strlen(udh) / 2 + 18;
    snprintf(pdu, sizeof(pdu), "00400D91683108108300F0000862112233445500%02X%s"
             "0053004D0053003A00720065007300650074", length, udh);
    return modem_decode_deliver_pdu(pdu, sms);
}

static void test_udh_and_unicode_boundaries(void)
{
    modem_sms_t sms;
    assert(decode_with_udh("0500032A0201", &sms));
    assert(sms.concat_ref == 42 && sms.concat_total == 2 && sms.concat_part == 1);
    assert(strcmp(sms.body, "SMS:reset") == 0);
    assert(decode_with_udh("06080412340202", &sms));
    assert(sms.concat_ref == 0x1234 && sms.concat_total == 2 && sms.concat_part == 2);
    /* A damaged segment must never be downgraded to a complete admin command. */
    const char *invalid[] = {
        "0500032A0001", /* zero total */
        "0500032A0200", /* zero part */
        "0500032A0203", /* part beyond total */
        "0500032A0901", /* exceeds reassembly capacity */
        "0400022A02",   /* wrong length for 8-bit concatenation */
        "0508032A0201", /* wrong length for 16-bit concatenation */
        "0600032A0201FF", /* dangling IEI */
        "0A00032A020100032B0201", /* duplicate concatenation IE */
        "0B00032A0201080412340201", /* mixed duplicate concatenation IE */
        "0500042A0201", /* IE exceeds UDHL */
    };
    for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i)
        assert(!decode_with_udh(invalid[i], &sms));
    assert(modem_decode_deliver_pdu("00000D91683108108300F0000862112233445500084F60597DD83DDE00", &sms));
    assert(strcmp(sms.body, "你好😀") == 0);
    assert(!modem_decode_deliver_pdu("00000D91683108108300F000086211223344550002D83D", &sms));
    /* GSM-7 packed 'hello'. */
    assert(modem_decode_deliver_pdu("00000D91683108108300F000006211223344550005E8329BFD06", &sms));
    assert(strcmp(sms.body, "hello") == 0);
}

int main(void)
{
    test_phone_normalization();
    test_ucs2_sms_command_decode();
    test_submit_pdu_and_limits();
    test_udh_and_unicode_boundaries();
    puts("modem protocol host tests passed");
    return 0;
}
