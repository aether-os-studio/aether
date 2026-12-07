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
static int64_t now;
static unsigned int logged, reset_logs, retry_logs;

void *ucalloc(size_t count, size_t size) { return calloc(count, size); }
void ufree(void *data) { free(data); }
int aether_log_print(enum aether_log_level level, const char *message,
                     size_t length) {
    assert(message != NULL && length != 0 && message[length - 1] != '\n');
    if (level == AETHER_LOG_WARN &&
        strstr(message, "resetting bulk transport") != NULL) {
        ++reset_logs;
    } else if (level == AETHER_LOG_WARN) {
        assert(strstr(message, "retrying bulk transport reset") != NULL);
        ++retry_logs;
    } else {
        assert(level == AETHER_LOG_ERROR);
        ++logged;
    }
    return AETHER_OK;
}
int64_t aether_clock(enum aether_clock kind) {
    (void)kind;
    return now;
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
static int poll_event(struct msc *msc, int result, uint32_t actual) {
    assert(msc->client.pending);
    msc->client.pending = false;
    callback(callback_context, result, actual);
    return poll(msc);
}
static void event(struct msc *msc, int result, uint32_t actual) {
    assert(poll_event(msc, result, actual) == AETHER_OK);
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
    /* READ(10) for a block and count that fit, as Linux sends USB disks. */
    assert(usb_get_le32(cbw) == 0x43425355 && cbw[14] == 10 &&
           cbw[15] == 0x28 && cbw[12] == USB_DIR_IN && be32(cbw + 17) == 8 &&
           cbw[22] == 0 && cbw[23] == 1);
    assert(submit(msc, BLOCK_DEVICE_READ, 8, NULL, 512, NULL, done) ==
           AETHER_BUSY);
    event(msc, AETHER_OK, 31);
    assert(msc->phase == DATA && issued.endpoint == 0x81 &&
           issued.length == 512);
}
static void check_condition(struct msc *msc, uint8_t format, uint8_t asc) {
    event(msc, AETHER_OK, 31);
    event(msc, AETHER_OK, msc->request_length);
    csw(msc, msc->tag, 0, 1);
    event(msc, AETHER_OK, 13);
    assert(msc->sense && issued.offset == SENSE_CBW_OFFSET);
    event(msc, AETHER_OK, 31);
    assert(issued.offset == SENSE_DATA_OFFSET && issued.length == 18);
    uint8_t *sense = (void *)(msc->client.buffer.mapping + issued.offset);
    memset(sense, 0, 18);
    sense[0] = format;
    if (format == 0x72) {
        sense[1] = 6;
        sense[2] = asc;
    } else {
        sense[2] = 6;
        sense[7] = 10;
        sense[12] = asc;
    }
    event(msc, AETHER_OK, 18);
    csw(msc, msc->tag, 0, 0);
    event(msc, AETHER_OK, 13);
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
    uint32_t first_tag = msc.tag;
    for (unsigned int i = 0; i < 5; ++i)
        event(&msc, AETHER_OK, 0);
    assert(calls == 2 && msc.phase == CBW && msc.tag != first_tag &&
           usb_get_le32(buffer + 4) == msc.tag && host_clears == 4);
    event(&msc, AETHER_OK, 31);
    event(&msc, AETHER_OK, 512);
    csw(&msc, msc.tag, 0, 0);
    event(&msc, AETHER_OK, 13);
    assert(calls == 3 && status == AETHER_OK && returned == 512);
    uint8_t payload[512];
    memset(payload, 0xa5, sizeof(payload));
    assert(submit(&msc, BLOCK_DEVICE_WRITE, 16, payload, sizeof(payload), NULL,
                  done) == AETHER_OK);
    for (unsigned int attempt = 0; attempt < 2; ++attempt) {
        assert(msc.phase == CBW && buffer[15] == 0x2a &&
               be32(buffer + 17) == 16);
        event(&msc, AETHER_OK, 31);
        assert(issued.endpoint == msc.output &&
               memcmp(buffer + issued.offset, payload, sizeof(payload)) == 0);
        event(&msc, AETHER_TIMED_OUT, 0);
        assert(msc.phase == RESET);
        for (unsigned int i = 0; i < 5; ++i)
            event(&msc, AETHER_OK, 0);
    }
    assert(calls == 4 && status == AETHER_TIMED_OUT && !msc.client.pending &&
           reset_logs == 1);
    submission = AETHER_BUSY;
    assert(submit(&msc, BLOCK_DEVICE_FLUSH, 0, NULL, 0, NULL, done) ==
           AETHER_OK);
    assert(busy(&msc) && !msc.client.pending && poll(&msc) == AETHER_OK);
    uint32_t flush_tag = msc.tag;
    submission = AETHER_OK;
    assert(poll(&msc) == AETHER_OK && msc.client.pending && msc.phase == CBW);
    /* The CBW reached the disk. Neither a full CSW queue nor a BUSY reply
     * from the host may cause a second CBW. */
    submission = AETHER_BUSY;
    event(&msc, AETHER_OK, 31);
    assert(msc.phase == CSW && busy(&msc) && !msc.client.pending);
    submission = AETHER_OK;
    assert(poll(&msc) == AETHER_OK && msc.client.pending);
    event(&msc, AETHER_BUSY, 0);
    assert(msc.phase == CSW && msc.client.pending && msc.tag == flush_tag);
    csw(&msc, flush_tag, 0, 0);
    event(&msc, AETHER_OK, 13);
    assert(calls == 5 && status == AETHER_OK && !busy(&msc));
    start_read(&msc);
    event(&msc, AETHER_BUSY, 0);
    now += (int64_t)IO_TIMEOUT_MS * 1000000;
    event(&msc, AETHER_BUSY, 0);
    assert(msc.phase == RESET);
    for (unsigned int i = 0; i < 5; ++i)
        event(&msc, AETHER_OK, 0);
    assert(msc.phase == CBW);
    event(&msc, AETHER_OK, 31);
    event(&msc, AETHER_OK, 512);
    csw(&msc, msc.tag, 0, 0);
    event(&msc, AETHER_OK, 13);
    assert(calls == 6 && status == AETHER_OK);
    start_read(&msc);
    event(&msc, USB_TRANSACTION_ERROR, 0);
    event(&msc, AETHER_OK, 0);
    assert(msc.phase == RESET_IN);
    event(&msc, AETHER_TIMED_OUT, 0);
    assert(calls == 6 && retry_logs == 1 && busy(&msc) && !msc.client.pending &&
           msc.retry_at > now);
    now = msc.retry_at - 1;
    assert(poll(&msc) == AETHER_OK && !msc.client.pending);
    ++now;
    assert(poll(&msc) == AETHER_OK && msc.phase == RESET);
    for (unsigned int i = 0; i < 5; ++i)
        event(&msc, AETHER_OK, 0);
    assert(msc.phase == CBW);
    event(&msc, AETHER_OK, 31);
    event(&msc, AETHER_OK, 512);
    csw(&msc, msc.tag, 0, 0);
    event(&msc, AETHER_OK, 13);
    assert(calls == 7 && status == AETHER_OK);
    start_read(&msc);
    event(&msc, USB_TRANSACTION_ERROR, 0);
    assert(poll_event(&msc, AETHER_CLOSED, 0) == AETHER_CLOSED);
    assert(calls == 8 && status == AETHER_CLOSED && !busy(&msc));
    assert(capacity(&msc, UINT64_MAX, 512) == AETHER_NOT_SUPPORTED);
    assert(capacity(&msc, 1, 513) == AETHER_NOT_SUPPORTED);
    assert(capacity(&msc, 1023, 4096) == AETHER_OK &&
           block.info.sectors == 8192);
    msc.ready = false;
    msc.probe = MODE_SENSE;
    msc.sense = true;
    msc.actual = 18;
    buffer[SENSE_DATA_OFFSET] = 0x70;
    buffer[SENSE_DATA_OFFSET + 2] = 5;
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
    /* Past 2^32 blocks only READ(16) can address the disk. */
    assert(submit(&msc, BLOCK_DEVICE_READ, UINT64_C(1) << 33, NULL, 512, NULL,
                  done) == AETHER_OK);
    assert(buffer[14] == 16 && buffer[15] == 0x88 && be32(buffer + 17) == 2 &&
           be32(buffer + 21) == 0 && be32(buffer + 25) == 1);
    event(&msc, AETHER_OK, 31);
    event(&msc, AETHER_OK, 512);
    csw(&msc, msc.tag, 0, 0);
    event(&msc, AETHER_OK, 13);
    assert(status == AETHER_OK && returned == 512);
    /* A residue that disagrees with what arrived is not an error. */
    start_read(&msc);
    event(&msc, AETHER_OK, 512);
    csw(&msc, msc.tag, 77, 0);
    event(&msc, AETHER_OK, 13);
    assert(status == AETHER_OK && returned == 512 && msc.phase == CSW);
    /* A reset unit attention is retried once with the same write payload.
     * Medium changes and deferred sense cannot authorize a write retry. */
    for (unsigned int attempt = 0; attempt < 4; ++attempt) {
        assert(submit(&msc, BLOCK_DEVICE_WRITE, 16, payload, sizeof(payload),
                      NULL, done) == AETHER_OK);
        unsigned int before = calls;
        uint32_t tag = msc.tag;
        check_condition(&msc,
                        attempt == 1   ? 0x72
                        : attempt == 3 ? 0x71
                                       : 0x70,
                        attempt == 2 ? 0x28 : 0x29);
        if (attempt < 2) {
            assert(calls == before && msc.phase == CBW && !msc.sense &&
                   msc.tag != tag && buffer[15] == 0x2a &&
                   be32(buffer + 17) == 16 &&
                   memcmp(buffer + DATA_OFFSET, payload, sizeof(payload)) == 0);
            if (attempt == 0) {
                event(&msc, AETHER_OK, 31);
                event(&msc, AETHER_OK, sizeof(payload));
                csw(&msc, msc.tag, 0, 0);
                event(&msc, AETHER_OK, 13);
            } else {
                check_condition(&msc, 0x70, 0x29);
            }
        }
        assert(calls == before + 1 && !busy(&msc) &&
               status == (attempt == 0 ? AETHER_OK : AETHER_FAULT));
    }
    /* An optional probe step that times out is skipped, not fatal. */
    msc.ready = false;
    msc.probe = MODE_SENSE;
    msc.failure = AETHER_OK;
    msc.block->info.readonly = false;
    assert(command_done(&msc, AETHER_TIMED_OUT) == AETHER_OK && msc.ready &&
           msc.failure == AETHER_OK && !msc.block->info.readonly);
    /* So is a short MODE SENSE reply. */
    msc.ready = false;
    msc.probe = MODE_SENSE;
    msc.actual = 2;
    assert(command_done(&msc, AETHER_OK) == AETHER_OK && msc.ready);
    /* A required step that fails is reported once. */
    msc.ready = false;
    msc.probe = CAPACITY10;
    msc.complete = NULL;
    finish(&msc, AETHER_FAULT);
    assert(logged == 1 && msc.failure == AETHER_FAULT);
    /* Get Max LUN failing is taken as one LUN. */
    msc.failure = AETHER_OK;
    msc.probe = INQUIRY;
    msc.phase = MAX_LUN;
    msc.result = AETHER_TIMED_OUT;
    assert(advance(&msc) == AETHER_OK && msc.phase == CBW &&
           buffer[15] == 0x12);
    free(buffer);
    puts("USB MSC: BOT commands, backpressure, stalls, CSW tags, reset "
         "recovery, optional sense and capacity validation passed");
    return 0;
}
