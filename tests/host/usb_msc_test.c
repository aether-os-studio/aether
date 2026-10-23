#include <assert.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include "../../drivers/block/usb-msc/msc.c"

static struct usb_transfer issued;
static void (*callback)(void *, int, uint32_t);
static void *callback_context;
static unsigned int calls, host_clears;
static int status;
static uint32_t returned;
static int submission;

void *ucalloc(size_t count, size_t size) { return calloc(count, size); }
void ufree(void *data) { free(data); }
int64_t aether_clock(enum aether_clock kind) {
    (void)kind;
    return 0;
}
void block_device_identifier(struct block_device *device, const char *scope,
                             const void *data, size_t length) {
    assert(scope != NULL && data != NULL && length != 0);
    device->info.stable = true;
}
int usb_client_open(struct usb_client *client, aether_handle_t endpoint) {
    (void)client;
    (void)endpoint;
    return AETHER_NOT_SUPPORTED;
}
void usb_client_close(struct usb_client *client) { client->pending = false; }
int usb_client_poll(struct usb_client *client) {
    (void)client;
    return AETHER_OK;
}
int usb_client_submit(struct usb_client *client,
                      const struct usb_transfer *request,
                      void (*complete)(void *, int, uint32_t), void *context) {
    if (submission != AETHER_OK)
        return submission;
    assert(!client->pending);
    issued = *request;
    callback = complete;
    callback_context = context;
    client->pending = true;
    return AETHER_OK;
}
int usb_client_clear_halt(struct usb_client *client, uint8_t endpoint,
                          void (*complete)(void *, int, uint32_t),
                          void *context) {
    assert(endpoint == 0x81 || endpoint == 2);
    ++host_clears;
    return usb_client_submit(client, &(struct usb_transfer){0}, complete,
                             context);
}
static void done(void *context, int result, void *data, uint32_t length) {
    (void)context;
    (void)data;
    ++calls;
    status = result;
    returned = length;
}
static void event(struct msc *msc, int result, uint32_t actual) {
    assert(msc->client.pending);
    msc->client.pending = false;
    callback(callback_context, result, actual);
    assert(poll(msc) == AETHER_OK);
}
static void csw(struct msc *msc, uint32_t tag, uint32_t residue,
                uint8_t result) {
    uint8_t *bytes = (void *)(msc->client.buffer.mapping + 32);
    usb_put_le32(bytes, 0x53425355);
    usb_put_le32(bytes + 4, tag);
    usb_put_le32(bytes + 8, residue);
    bytes[12] = result;
}
static void start_read(struct msc *msc) {
    assert(submit(msc, BLOCK_DEVICE_READ, 8, NULL, 512, NULL, done) ==
           AETHER_OK);
    assert(msc->phase == CBW && issued.endpoint == 2 && issued.length == 31);
    const uint8_t *cbw = (void *)msc->client.buffer.mapping;
    assert(usb_get_le32(cbw) == 0x43425355 && cbw[15] == 0x88 &&
           cbw[12] == USB_DIR_IN);
    assert(submit(msc, BLOCK_DEVICE_READ, 8, NULL, 512, NULL, done) ==
           AETHER_BUSY);
    event(msc, AETHER_OK, 31);
    assert(msc->phase == DATA && issued.endpoint == 0x81 &&
           issued.length == 512);
}
int main(void) {
    uint8_t *buffer = calloc(1, USB_MAX_TRANSFER);
    assert(buffer != NULL);
    struct block_device block = {0};
    struct msc msc = {.block = &block,
                      .input = 0x81,
                      .output = 2,
                      .ready = true,
                      .physical_block = 512,
                      .client.buffer = {.mapping = (uintptr_t)buffer,
                                        .size = USB_MAX_TRANSFER}};
    start_read(&msc);
    event(&msc, AETHER_OK, 512);
    csw(&msc, msc.tag, 0, 0);
    event(&msc, AETHER_OK, 13);
    assert(calls == 1 && status == AETHER_OK && returned == 512);
    start_read(&msc);
    event(&msc, USB_STALL, 0);
    assert(msc.phase == DATA_CLEAR &&
           issued.setup.request == USB_CLEAR_FEATURE);
    event(&msc, AETHER_OK, 0);
    assert(msc.phase == DATA_HOST);
    event(&msc, AETHER_OK, 0);
    assert(msc.phase == CSW);
    event(&msc, USB_STALL, 0);
    assert(msc.phase == CSW_CLEAR);
    event(&msc, AETHER_OK, 0);
    event(&msc, AETHER_OK, 0);
    csw(&msc, msc.tag, 512, 0);
    event(&msc, AETHER_OK, 13);
    assert(calls == 2 && status == AETHER_FAULT);
    start_read(&msc);
    event(&msc, AETHER_OK, 512);
    csw(&msc, msc.tag + 1, 0, 0);
    event(&msc, AETHER_OK, 13);
    assert(msc.phase == RESET && issued.setup.request == 0xff);
    for (unsigned int i = 0; i < 5; ++i)
        event(&msc, AETHER_OK, 0);
    assert(calls == 3 && status == AETHER_FAULT && host_clears == 4);
    submission = AETHER_BUSY;
    assert(submit(&msc, BLOCK_DEVICE_FLUSH, 0, NULL, 0, NULL, done) ==
           AETHER_BUSY);
    assert(msc.complete == NULL && !msc.command);
    submission = AETHER_OK;
    assert(capacity(&msc, UINT64_MAX, 512) == AETHER_NOT_SUPPORTED);
    assert(capacity(&msc, 1, 513) == AETHER_NOT_SUPPORTED);
    assert(capacity(&msc, 1023, 4096) == AETHER_OK &&
           block.info.sectors == 8192);
    msc.ready = false;
    msc.probe = MODE_SENSE;
    msc.sense = true;
    msc.actual = 18;
    buffer[DATA_OFFSET + 2] = 5;
    assert(command_done(&msc, AETHER_OK) == AETHER_OK && msc.ready);
    msc.physical_block = 512;
    assert(DATA_OFFSET + MSC_TRANSFER <= msc.client.buffer.size);
    assert(submit(&msc, BLOCK_DEVICE_READ, 0, NULL, MSC_TRANSFER, NULL, done) ==
           AETHER_OK);
    assert(usb_get_le32(buffer + 8) == MSC_TRANSFER);
    event(&msc, AETHER_OK, 31);
    assert(issued.offset == DATA_OFFSET && issued.length == MSC_TRANSFER);
    event(&msc, AETHER_OK, MSC_TRANSFER);
    csw(&msc, msc.tag, 0, 0);
    event(&msc, AETHER_OK, 13);
    assert(status == AETHER_OK && returned == MSC_TRANSFER);
    free(buffer);
    puts("USB MSC: BOT commands, backpressure, stalls, CSW tags, reset "
         "recovery, optional sense and capacity validation passed");
    return 0;
}
