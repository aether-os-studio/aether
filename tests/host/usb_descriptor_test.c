#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <aether/usb.h>

extern size_t usb_test_allocations;
extern int usb_test_fail_after;

static const uint8_t configuration[] = {
    9,    2, 32, 0, 1,    1, 0, 0x80, 50, 9, 4, 0,    0, 2, 8, 6,
    0x50, 0, 7,  5, 0x81, 2, 0, 2,    0,  7, 5, 0x02, 2, 0, 2, 0};

static void descriptors(void) {
    struct usb_configuration parsed;
    assert(usb_parse_configuration(configuration, sizeof(configuration),
                                   USB_SPEED_HIGH, &parsed) == 0);
    assert(parsed.value == 1 && parsed.interface_count == 1 &&
           parsed.endpoint_count == 2);
    assert(parsed.interfaces[0].class == 8 &&
           parsed.interfaces[0].protocol == 0x50);
    assert(parsed.endpoints[0].address == 0x81 &&
           parsed.endpoints[1].max_packet == 512);
    usb_configuration_destroy(&parsed);
    for (size_t length = 0; length < sizeof(configuration); ++length)
        assert(usb_parse_configuration(configuration, length, USB_SPEED_HIGH,
                                       &parsed) != 0);
    for (size_t offset = 0; offset < sizeof(configuration); ++offset) {
        for (unsigned int value = 0; value < 256; ++value) {
            uint8_t mutated[sizeof(configuration)];
            memcpy(mutated, configuration, sizeof(mutated));
            mutated[offset] = (uint8_t)value;
            if (usb_parse_configuration(mutated, sizeof(mutated),
                                        USB_SPEED_HIGH, &parsed) == 0)
                usb_configuration_destroy(&parsed);
        }
    }
    uint8_t invalid[sizeof(configuration)];
    memcpy(invalid, configuration, sizeof(invalid));
    invalid[27] = 0x81;
    assert(usb_parse_configuration(invalid, sizeof(invalid), USB_SPEED_HIGH,
                                   &parsed) != 0);
    memcpy(invalid, configuration, sizeof(invalid));
    invalid[22] = 0xff;
    assert(usb_parse_configuration(invalid, sizeof(invalid), USB_SPEED_HIGH,
                                   &parsed) != 0);
    assert(usb_parse_configuration(configuration, sizeof(configuration),
                                   USB_SPEED_LOW, &parsed) != 0);

    uint8_t superspeed[] = {9,    2, 44, 0, 1,  1,    0,  0x80, 10, 9,    4,
                            0,    0, 2,  8, 6,  0x50, 0,  7,    5,  0x81, 2,
                            0,    4, 0,  6, 48, 15,   0,  0,    0,  7,    5,
                            0x02, 2, 0,  4, 0,  6,    48, 7,    0,  0,    0};
    assert(usb_parse_configuration(superspeed, sizeof(superspeed),
                                   USB_SPEED_SUPER, &parsed) == 0);
    assert(parsed.endpoints[0].burst == 15 && parsed.max_power_ma == 80);
    usb_configuration_destroy(&parsed);
    superspeed[26] = 47;
    assert(usb_parse_configuration(superspeed, sizeof(superspeed),
                                   USB_SPEED_SUPER, &parsed) != 0);

    uint8_t identity[] = {18,   1,    0,    2, 0, 0, 0, 64, 0x34,
                          0x12, 0x78, 0x56, 0, 1, 0, 0, 0,  1};
    struct usb_identity device;
    assert(usb_parse_identity(identity, sizeof(identity), USB_SPEED_HIGH,
                              &device) == 0);
    assert(device.vendor == 0x1234 && device.product == 0x5678 &&
           device.ep0_packet == 64);
    identity[7] = 9;
    assert(usb_parse_identity(identity, sizeof(identity), USB_SPEED_SUPER,
                              &device) == 0);
    assert(device.ep0_packet == 512);
    assert(usb_parse_identity(identity, sizeof(identity), USB_SPEED_HIGH,
                              &device) != 0);
}

static void finished(struct usb_transfer *transfer, int result) {
    (void)transfer;
    (void)result;
}

static void transfer_bounds(void) {
    struct usb_dma dma = {.memory = 1, .size = 4096};
    struct usb_transfer transfer = {.buffer = &dma,
                                    .length = 512,
                                    .endpoint = 0x81,
                                    .type = USB_BULK,
                                    .timeout_ms = 1000,
                                    .complete = finished};
    assert(usb_transfer_validate(&transfer) == 0);
    transfer.offset = SIZE_MAX;
    assert(usb_transfer_validate(&transfer) == AETHER_INVALID);
    transfer.offset = 4096 - 511;
    assert(usb_transfer_validate(&transfer) == AETHER_INVALID);
    transfer.offset = 0;
    transfer.endpoint = 0x91;
    assert(usb_transfer_validate(&transfer) == AETHER_INVALID);
    transfer.endpoint = 0;
    transfer.type = USB_CONTROL;
    transfer.setup.length = 511;
    assert(usb_transfer_validate(&transfer) == AETHER_INVALID);
    transfer.setup.length = 512;
    assert(usb_transfer_validate(&transfer) == 0);
    uint8_t setup[8];
    transfer.setup = (struct usb_setup){0x80, 6, 0x1234, 0x5678, 0x9abc};
    usb_setup_encode(setup, &transfer.setup);
    assert(memcmp(setup, "\x80\x06\x34\x12\x78\x56\xbc\x9a", 8) == 0);
}

int main(void) {
    descriptors();
    transfer_bounds();
    struct usb_configuration parsed;
    for (int fail = 0; fail < 2; ++fail) {
        usb_test_fail_after = fail;
        assert(usb_parse_configuration(configuration, sizeof(configuration),
                                       USB_SPEED_HIGH,
                                       &parsed) == AETHER_NO_MEMORY);
        assert(usb_test_allocations == 0);
    }
    usb_test_fail_after = -1;
    assert(usb_test_allocations == 0);
    puts("usb descriptors: USB2/USB3, hostile lengths, endpoint limits and "
         "transfer bounds passed");
}
