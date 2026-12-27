#include <arch/io.h>
#include <arch/platform.h>

static uint16_t rtc_port;

static uint8_t cmos_read(uint8_t index) {
    io_write8(rtc_port, (uint8_t)(index | 0x80));
    return io_read8((uint16_t)(rtc_port + 1));
}

static void cmos_nmi_enable(void) { io_write8(rtc_port, 0); }

static uint32_t bcd(uint8_t value) {
    return (uint32_t)(value & 15) + (uint32_t)(value >> 4) * 10;
}

static int64_t days_from_civil(int64_t year, unsigned int month,
                               unsigned int day) {
    year -= month <= 2;
    int64_t era = (year >= 0 ? year : year - 399) / 400;
    unsigned int year_of_era = (unsigned int)(year - era * 400);
    unsigned int adjusted = month > 2 ? month - 3 : month + 9;
    unsigned int day_of_year = (153 * adjusted + 2) / 5 + day - 1;
    unsigned int day_of_era =
        year_of_era * 365 + year_of_era / 4 - year_of_era / 100 + day_of_year;
    return era * 146097 + day_of_era - 719468;
}

bool arch_rtc_init(const struct boot_info *info) {
    const struct boot_device *device = boot_device_find(info, BOOT_DEVICE_RTC);
    if (device == NULL || device->resource_count == 0 ||
        device->resources[0].type != BOOT_RESOURCE_IOPORT ||
        device->resources[0].base > UINT16_MAX - 2 ||
        device->resources[0].size < 2)
        return false;
    rtc_port = (uint16_t)device->resources[0].base;
    return true;
}

bool arch_rtc_seconds(uint64_t *seconds) {
    if (rtc_port == 0 || seconds == NULL)
        return false;
    for (unsigned int retry = 0; retry < 100000; ++retry) {
        if ((cmos_read(10) & 0x80) != 0) {
            cmos_nmi_enable();
            arch_relax();
            continue;
        }
        uint8_t second = cmos_read(0);
        uint8_t minute = cmos_read(2);
        uint8_t hour = cmos_read(4);
        uint8_t day = cmos_read(7);
        uint8_t month = cmos_read(8);
        uint8_t year = cmos_read(9);
        uint8_t status = cmos_read(11);
        bool unstable = (cmos_read(10) & 0x80) != 0 || second != cmos_read(0);
        cmos_nmi_enable();
        if (unstable)
            continue;
        bool binary = (status & 4) != 0;
        bool hour_24 = (status & 2) != 0;
        bool pm = (hour & 0x80) != 0;
        hour &= 0x7f;
        uint32_t converted_second = binary ? second : bcd(second);
        uint32_t converted_minute = binary ? minute : bcd(minute);
        uint32_t converted_hour = binary ? hour : bcd(hour);
        uint32_t converted_day = binary ? day : bcd(day);
        uint32_t converted_month = binary ? month : bcd(month);
        uint32_t converted_year = binary ? year : bcd(year);
        if (converted_second > 59 || converted_minute > 59 ||
            converted_hour > (hour_24 ? 23U : 12U) || converted_day == 0 ||
            converted_day > 31 || converted_month == 0 ||
            converted_month > 12 || converted_year > 99)
            return false;
        if (!hour_24) {
            converted_hour %= 12;
            if (pm)
                converted_hour += 12;
        }
        int64_t full_year = converted_year >= 70
                                ? 1900 + (int64_t)converted_year
                                : 2000 + (int64_t)converted_year;
        int64_t days =
            days_from_civil(full_year, converted_month, converted_day);
        if (days < 0)
            return false;
        *seconds = (uint64_t)days * 86400 + converted_hour * 3600 +
                   converted_minute * 60 + converted_second;
        return true;
    }
    return false;
}
