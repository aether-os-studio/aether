#include "msc.h"
#include <block/blockserver/cache.h>
#include <aether/block.h>
#include <aether/format.h>
#include <aether/string.h>
#include <aether/syscall.h>
#include <aether/umalloc.h>
#include <aether/usb-service.h>

#define DATA_OFFSET 4096U
/* Keep the original CBW and outbound payload intact during REQUEST SENSE. */
#define SENSE_CBW_OFFSET 64U
#define SENSE_DATA_OFFSET 128U
#define MSC_TRANSFER AETHER_BLOCK_MAX_TRANSFER
#define COMMAND_FAILED (-67)
/* Linux's usb-storage times out SCSI I/O after 30 s; the probe stays short so
 * a device that hangs on an optional query is not waited on for long. */
#define PROBE_TIMEOUT_MS 5000U
#define IO_TIMEOUT_MS 30000U
#define RESET_RETRY_NS INT64_C(100000000)
/* Becoming ready after a reset takes some drives several seconds. */
#define READY_RETRIES 100U

enum phase {
    MAX_LUN,
    CBW,
    DATA,
    CSW,
    DATA_CLEAR,
    DATA_HOST,
    CSW_CLEAR,
    CSW_HOST,
    RESET,
    RESET_IN,
    RESET_IN_HOST,
    RESET_OUT,
    RESET_OUT_HOST,
    DEVICE_ID,
    LANG_ID,
    SERIAL_ID
};

enum probe {
    INQUIRY,
    DEVICE_IDENTIFIERS,
    UNIT_SERIAL,
    TEST_READY,
    CAPACITY10,
    CAPACITY16,
    MODE_SENSE,
    PROBED
};

struct msc {
    struct usb_client client;
    struct block_device *block;
    block_device_complete complete;
    void *context;
    uint32_t tag, length, actual, physical_block, request_length;
    uint8_t input, output, interface, phase, probe, retries, serial_index;
    uint16_t language;
    uint8_t vendor[24], usb_vendor[4];
    uint32_t transferred;
    bool incoming, done, ready, command, sense, csw_retry, io_retried;
    bool reset_retried;
    int result, failure, recovery_error;
    int64_t retry_at, busy_deadline, next_reset_log;
};

static uint32_t be32(const uint8_t *bytes) {
    return (uint32_t)bytes[0] << 24 | (uint32_t)bytes[1] << 16 |
           (uint32_t)bytes[2] << 8 | bytes[3];
}

static void put_be32(uint8_t *bytes, uint32_t value) {
    for (unsigned int i = 0; i < 4; ++i)
        bytes[i] = (uint8_t)(value >> (24U - i * 8U));
}

static void put_be64(uint8_t *bytes, uint64_t value) {
    put_be32(bytes, (uint32_t)(value >> 32));
    put_be32(bytes + 4, (uint32_t)value);
}

static void transferred(void *context, int result, uint32_t actual) {
    struct msc *msc = context;
    msc->done = true;
    msc->result = result;
    msc->transferred = actual;
    if (msc->phase == DATA)
        msc->actual = actual;
    else if (result == AETHER_OK && ((msc->phase == CBW && actual != 31) ||
                                     (msc->phase == CSW && actual != 13)))
        msc->result = AETHER_FAULT;
}

static void transfer_done(struct usb_transfer *request, int result) {
    transferred(request->context, result, request->actual);
}

static int submit_phase(struct msc *msc, uint8_t phase) {
    struct usb_transfer request = {.buffer = &msc->client.buffer,
                                   .complete = transfer_done,
                                   .context = msc,
                                   .type = USB_BULK,
                                   .timeout_ms = msc->ready ? IO_TIMEOUT_MS
                                                            : PROBE_TIMEOUT_MS,
                                   .flags = USB_SHORT_OK};
    if (phase == CBW) {
        request.endpoint = msc->output;
        request.length = 31;
        request.offset = msc->sense ? SENSE_CBW_OFFSET : 0;
    } else if (phase == DATA) {
        request.endpoint = msc->incoming ? msc->input : msc->output;
        request.length = msc->length;
        request.offset = msc->sense ? SENSE_DATA_OFFSET : DATA_OFFSET;
    } else if (phase == CSW) {
        request.endpoint = msc->input;
        request.offset = 32;
        request.length = 13;
    } else if (phase == DATA_HOST || phase == CSW_HOST ||
               phase == RESET_IN_HOST || phase == RESET_OUT_HOST) {
        return usb_client_clear_halt(
            &msc->client,
            phase == RESET_OUT_HOST || (phase == DATA_HOST && !msc->incoming)
                ? msc->output
                : msc->input,
            transferred, msc);
    } else {
        request.type = USB_CONTROL;
        request.timeout_ms = PROBE_TIMEOUT_MS;
        if (phase == DEVICE_ID || phase == LANG_ID || phase == SERIAL_ID) {
            request.offset = DATA_OFFSET;
            request.length = phase == DEVICE_ID ? 18 : 255;
            request.setup = (struct usb_setup){
                .request_type = USB_DIR_IN,
                .request = USB_GET_DESCRIPTOR,
                .length = (uint16_t)request.length,
                .value =
                    phase == DEVICE_ID
                        ? USB_DESC_DEVICE << 8
                        : (uint16_t)(USB_DESC_STRING << 8 |
                                     (phase == SERIAL_ID ? msc->serial_index
                                                         : 0)),
                .index = phase == SERIAL_ID ? msc->language : 0};
        } else if (phase == MAX_LUN) {
            request.offset = DATA_OFFSET;
            request.length = 1;
            request.setup = (struct usb_setup){.request_type = 0xa1,
                                               .request = 0xfe,
                                               .index = msc->interface,
                                               .length = 1};
        } else if (phase == RESET) {
            request.setup = (struct usb_setup){
                .request_type = 0x21, .request = 0xff, .index = msc->interface};
        } else {
            request.setup = (struct usb_setup){
                .request_type = 2,
                .request = USB_CLEAR_FEATURE,
                .index = phase == RESET_OUT ||
                                 (phase == DATA_CLEAR && !msc->incoming)
                             ? msc->output
                             : msc->input};
        }
    }
    return usb_client_submit(&msc->client, &request, transferred, msc);
}

static int transfer(struct msc *msc, uint8_t phase) {
    msc->phase = phase;
    msc->done = false;
    int result = submit_phase(msc, phase);
    if (result == AETHER_BUSY) {
        transferred(msc, result, 0);
        return AETHER_OK;
    }
    return result;
}

static int command(struct msc *msc, const uint8_t *cdb, uint8_t size,
                   uint32_t length, bool input) {
    uint8_t *cbw = (void *)(msc->client.buffer.mapping +
                            (msc->sense ? SENSE_CBW_OFFSET : 0));
    memset(cbw, 0, 31);
    usb_put_le32(cbw, 0x43425355);
    usb_put_le32(cbw + 4, ++msc->tag);
    usb_put_le32(cbw + 8, length);
    cbw[12] = input ? USB_DIR_IN : 0;
    cbw[14] = size;
    memcpy(cbw + 15, cdb, size);
    msc->length = length;
    msc->actual = 0;
    msc->incoming = input;
    msc->csw_retry = false;
    msc->command = true;
    int result = transfer(msc, CBW);
    if (result != AETHER_OK)
        msc->command = false;
    return result;
}

static void report(const struct msc *msc, enum aether_log_level level,
                   const char *message, int result) {
    char line[128];
    int length = usnprintf(
        line, sizeof(line),
        "usb-msc: device %llu %s (probe %u, phase %u, tag %u, status %d)",
        (unsigned long long)msc->client.id, message, (unsigned int)msc->probe,
        (unsigned int)msc->phase, msc->tag, result);
    if (length > 0)
        (void)aether_log_print(
            level, line,
            (size_t)length < sizeof(line) ? (size_t)length : sizeof(line) - 1);
}

static void finish(struct msc *msc, int result) {
    msc->command = false;
    msc->done = false;
    if (msc->complete != NULL) {
        block_device_complete complete = msc->complete;
        void *context = msc->context;
        msc->complete = NULL;
        complete(context, result,
                 (void *)(msc->client.buffer.mapping + DATA_OFFSET),
                 result == AETHER_OK ? msc->request_length : 0);
    } else if (result != AETHER_OK) {
        report(msc, AETHER_LOG_ERROR, "probe failed", result);
        msc->failure = result;
    }
}

static int capacity(struct msc *msc, uint64_t last, uint32_t block) {
    if (block < 512 || block > 4096 || (block & (block - 1U)) != 0 ||
        last == UINT64_MAX || last + 1U > UINT64_MAX / (block / 512U))
        return AETHER_NOT_SUPPORTED;
    msc->physical_block = block;
    msc->block->info.sectors = (last + 1U) * (block / 512U);
    return AETHER_OK;
}

static int probe(struct msc *msc) {
    uint8_t cdb[16] = {0};
    uint8_t size = 6;
    uint32_t length = 0;
    switch (msc->probe) {
    case INQUIRY:
        cdb[0] = 0x12;
        cdb[4] = 36;
        length = 36;
        break;
    case DEVICE_IDENTIFIERS:
    case UNIT_SERIAL:
        cdb[0] = 0x12;
        cdb[1] = 1;
        cdb[2] = msc->probe == DEVICE_IDENTIFIERS ? 0x83 : 0x80;
        cdb[4] = 255;
        length = 255;
        break;
    case TEST_READY:
        break;
    case CAPACITY10:
        cdb[0] = 0x25;
        size = 10;
        length = 8;
        break;
    case CAPACITY16:
        cdb[0] = 0x9e;
        cdb[1] = 0x10;
        cdb[13] = 32;
        size = 16;
        length = 32;
        break;
    case MODE_SENSE:
        cdb[0] = 0x1a;
        cdb[2] = 0x3f;
        cdb[4] = 4;
        length = 4;
        break;
    default:
        msc->ready = true;
        return AETHER_OK;
    }
    return command(msc, cdb, size, length, true);
}

/* Identifiers and the write-protect bit are nice to have. Linux does not even
 * ask a USB disk for VPD pages, since many answer them badly or not at all. */
static bool optional_step(const struct msc *msc) {
    return !msc->ready &&
           (msc->probe == DEVICE_IDENTIFIERS || msc->probe == UNIT_SERIAL ||
            msc->probe == MODE_SENSE);
}

static int skip_step(struct msc *msc) {
    ++msc->probe;
    return msc->probe == TEST_READY ? transfer(msc, DEVICE_ID) : probe(msc);
}

static int retry_io(struct msc *msc) {
    uint8_t *cbw = (void *)msc->client.buffer.mapping;
    usb_put_le32(cbw + 4, ++msc->tag);
    msc->io_retried = true;
    msc->command = true;
    msc->actual = 0;
    msc->length = msc->request_length;
    msc->incoming = cbw[12] == USB_DIR_IN;
    msc->csw_retry = false;
    return transfer(msc, CBW);
}

static int command_done(struct msc *msc, int result) {
    uint8_t *data = (void *)(msc->client.buffer.mapping + DATA_OFFSET);
    msc->command = false;
    if (msc->sense) {
        msc->sense = false;
        const uint8_t *sense =
            (void *)(msc->client.buffer.mapping + SENSE_DATA_OFFSET);
        unsigned int key = 0xff, asc = 0xff;
        uint8_t format = msc->actual ? sense[0] & 0x7fU : 0;
        if (result == AETHER_OK && (format == 0x70 || format == 0x71) &&
            msc->actual >= 3) {
            key = sense[2] & 15U;
            if (msc->actual >= 14 && sense[7] >= 6)
                asc = sense[12];
        } else if (result == AETHER_OK && (format == 0x72 || format == 0x73) &&
                   msc->actual >= 4) {
            key = sense[1] & 15U;
            asc = sense[2];
        }
        if (msc->ready) {
            /* Current UNIT ATTENTION after a reset: this command did not run.
             * A medium change or a deferred error cannot be retried this way.
             */
            if ((format == 0x70 || format == 0x72) && key == 6 && asc == 0x29 &&
                !msc->io_retried)
                return retry_io(msc);
        }
        if (!msc->ready && result == AETHER_OK && (key == 6 || key == 2) &&
            msc->retries++ < READY_RETRIES) {
            msc->retry_at =
                aether_clock(AETHER_CLOCK_MONOTONIC) + INT64_C(100000000);
            return AETHER_OK;
        }
        if (result != AETHER_CLOSED && optional_step(msc))
            return skip_step(msc);
        if (key == 7)
            msc->block->info.readonly = true;
        finish(msc, AETHER_FAULT);
        return AETHER_OK;
    }
    if (result == COMMAND_FAILED) {
        static const uint8_t sense[] = {3, 0, 0, 0, 18, 0};
        msc->sense = true;
        return command(msc, sense, sizeof(sense), 18, true);
    }
    if (result != AETHER_OK && result != AETHER_CLOSED && optional_step(msc))
        return skip_step(msc);
    if (result != AETHER_OK || msc->ready) {
        if (result == AETHER_OK && msc->actual != msc->length)
            result = AETHER_FAULT;
        finish(msc, result);
        return AETHER_OK;
    }
    switch (msc->probe) {
    case INQUIRY:
        /* Fewer than 36 bytes is short but usable, as Linux takes it. */
        if (msc->actual < 5 || (data[0] & 31U) != 0)
            return AETHER_NOT_SUPPORTED;
        if (msc->actual < 36)
            memset(data + msc->actual, 0, 36U - msc->actual);
        memcpy(msc->vendor, data + 8, sizeof(msc->vendor));
        break;
    case DEVICE_IDENTIFIERS:
        if (msc->actual >= 4 && data[1] == 0x83) {
            size_t end = 4U + ((size_t)data[2] << 8 | data[3]);
            size_t best = 0;
            uint8_t best_type = 0;
            for (size_t at = 4; at + 4 <= end && end <= msc->actual;) {
                size_t length = data[at + 3];
                if (length > end - at - 4U)
                    break;
                uint8_t type = data[at + 1] & 15U;
                uint8_t code = data[at] & 15U;
                bool valid =
                    (type == 3 && code == 1 && (length == 8 || length == 16)) ||
                    (type == 2 && code == 1 &&
                     (length == 8 || length == 12 || length == 16)) ||
                    (type == 1 && code == 2 && length > 8);
                if ((data[at + 1] & 0x30U) == 0 && valid && type > best_type) {
                    best = at;
                    best_type = type;
                }
                at += 4U + length;
            }
            if (best != 0) {
                size_t length = data[best + 3];
                for (size_t i = 0; i < length; ++i)
                    data[i + 1U] = data[best + 4U + i];
                data[0] = best_type;
                block_device_identifier(msc->block, "scsi-device-id", data,
                                        length + 1U);
            }
        }
        if (msc->block->info.stable)
            ++msc->probe;
        break;
    case UNIT_SERIAL:
        if (msc->actual >= 4 && data[1] == 0x80) {
            size_t length = (size_t)data[2] << 8 | data[3];
            while (length != 0 && length + 4U <= msc->actual &&
                   (data[length + 3U] == 0 || data[length + 3U] == ' '))
                --length;
            if (length != 0 && length + 4U <= msc->actual) {
                for (size_t i = length; i != 0; --i)
                    data[sizeof(msc->vendor) + i - 1U] = data[4U + i - 1U];
                memcpy(data, msc->vendor, sizeof(msc->vendor));
                block_device_identifier(msc->block, "scsi-unit-serial", data,
                                        length + sizeof(msc->vendor));
            }
        }
        if (!msc->block->info.stable) {
            msc->probe = TEST_READY;
            return transfer(msc, DEVICE_ID);
        }
        break;
    case CAPACITY10:
        if (msc->actual != 8)
            return AETHER_FAULT;
        if (be32(data) == UINT32_MAX)
            break;
        result = capacity(msc, be32(data), be32(data + 4));
        ++msc->probe;
        break;
    case CAPACITY16:
        if (msc->actual < 12)
            return AETHER_FAULT;
        result = capacity(msc, (uint64_t)be32(data) << 32 | be32(data + 4),
                          be32(data + 8));
        break;
    case MODE_SENSE:
        if (msc->actual >= 4)
            msc->block->info.readonly = (data[2] & 0x80U) != 0;
        break;
    default:
        break;
    }
    if (result != AETHER_OK)
        return result;
    ++msc->probe;
    return probe(msc);
}

static int recover(struct msc *msc, int result) {
    if (result == AETHER_CLOSED)
        return result;
    int64_t now = aether_clock(AETHER_CLOCK_MONOTONIC);
    if (now >= msc->next_reset_log) {
        report(msc, AETHER_LOG_WARN, "resetting bulk transport", result);
        msc->next_reset_log = now + INT64_C(5000000000);
    }
    msc->recovery_error = result;
    msc->reset_retried = false;
    return transfer(msc, RESET);
}

static int advance(struct msc *msc) {
    if (msc->phase == DEVICE_ID || msc->phase == LANG_ID ||
        msc->phase == SERIAL_ID) {
        const uint8_t *data =
            (void *)(msc->client.buffer.mapping + DATA_OFFSET);
        if (msc->result == AETHER_CLOSED)
            return AETHER_CLOSED;
        if (msc->result != AETHER_OK)
            return probe(msc);
        if (msc->phase == DEVICE_ID && msc->transferred == 18 &&
            data[1] == USB_DESC_DEVICE && data[16] != 0) {
            msc->serial_index = data[16];
            memcpy(msc->usb_vendor, data + 8, sizeof(msc->usb_vendor));
            return transfer(msc, LANG_ID);
        }
        if (msc->phase == LANG_ID && msc->transferred >= 4 && data[0] >= 4 &&
            data[0] <= msc->transferred && data[1] == USB_DESC_STRING) {
            msc->language = usb_get_le16(data + 2);
            return transfer(msc, SERIAL_ID);
        }
        if (msc->phase == SERIAL_ID && msc->transferred >= 4 && data[0] >= 4 &&
            data[0] <= msc->transferred && (data[0] & 1U) == 0 &&
            data[1] == USB_DESC_STRING) {
            size_t length = data[0] - 2U;
            uint8_t *serial =
                (void *)(msc->client.buffer.mapping + DATA_OFFSET);
            for (size_t i = length; i != 0; --i)
                serial[sizeof(msc->usb_vendor) + i - 1U] = serial[2U + i - 1U];
            memcpy(serial, msc->usb_vendor, sizeof(msc->usb_vendor));
            block_device_identifier(msc->block, "usb-unit-serial", serial,
                                    length + sizeof(msc->usb_vendor));
        }
        return probe(msc);
    }

    /* Many single-LUN devices fail Get Max LUN; Linux then assumes LUN 0. */
    if (msc->phase == MAX_LUN) {
        if (msc->result == AETHER_CLOSED)
            return msc->result;
        return probe(msc);
    }
    if (msc->result != AETHER_OK) {
        if (msc->result == USB_STALL && msc->phase == DATA)
            return transfer(msc, DATA_CLEAR);
        if (msc->result == USB_STALL && msc->phase == CSW && !msc->csw_retry) {
            msc->csw_retry = true;
            return transfer(msc, CSW_CLEAR);
        }
        if (msc->phase >= RESET)
            return msc->result;
        return recover(msc, msc->result);
    }
    switch (msc->phase) {
    case CBW:
        return transfer(msc, msc->length != 0 ? DATA : CSW);
    case DATA:
        return transfer(msc, CSW);
    case CSW: {
        const uint8_t *csw = (void *)(msc->client.buffer.mapping + 32);
        /* The residue is not checked against what arrived: many devices
         * report 0 after a short reply, and Linux trusts the bytes. */
        if (usb_get_le32(csw) != 0x53425355 ||
            usb_get_le32(csw + 4) != msc->tag || csw[12] > 1)
            return recover(msc, AETHER_FAULT);
        return command_done(msc, csw[12] != 0 ? COMMAND_FAILED : AETHER_OK);
    }
    case DATA_CLEAR:
        return transfer(msc, DATA_HOST);
    case CSW_CLEAR:
        return transfer(msc, CSW_HOST);
    case DATA_HOST:
    case CSW_HOST:
        return transfer(msc, CSW);
    case RESET:
        return transfer(msc, RESET_IN);
    case RESET_IN:
        return transfer(msc, RESET_IN_HOST);
    case RESET_IN_HOST:
        return transfer(msc, RESET_OUT);
    case RESET_OUT:
        return transfer(msc, RESET_OUT_HOST);
    case RESET_OUT_HOST: {
        int failure = msc->recovery_error;
        msc->recovery_error = AETHER_OK;
        /* The reset and both halt clears leave the CBW and data intact.
         * Retry the same sector request once before completing its caller. */
        if (msc->complete != NULL && !msc->sense && !msc->io_retried)
            return retry_io(msc);
        return command_done(msc, failure);
    }
    default:
        return AETHER_FAULT;
    }
}

static int poll(void *state) {
    struct msc *msc = state;
    int result = usb_client_poll(&msc->client);
    if (result != AETHER_OK)
        return result;
    if (msc->done) {
        msc->done = false;
        /* BUSY means this phase never reached the endpoint. Resubmit only
         * that phase, whether the queue or the host rejected it. */
        if (msc->result == AETHER_BUSY) {
            int64_t now = aether_clock(AETHER_CLOCK_MONOTONIC);
            if (msc->busy_deadline == 0)
                msc->busy_deadline =
                    now + (msc->ready ? IO_TIMEOUT_MS : PROBE_TIMEOUT_MS) *
                              INT64_C(1000000);
            if (now < msc->busy_deadline) {
                result = transfer(msc, msc->phase);
                if (result == AETHER_OK)
                    return AETHER_OK;
                msc->result = result;
            } else {
                msc->result = AETHER_TIMED_OUT;
            }
        }
        msc->busy_deadline = 0;
        result = advance(msc);
        /* A synchronous submission failure after the CBW may also leave
         * the device expecting data or status for the current command. */
        if (result != AETHER_OK && msc->ready && msc->phase < RESET)
            result = recover(msc, result);
    } else if (msc->retry_at != 0 &&
               aether_clock(AETHER_CLOCK_MONOTONIC) >= msc->retry_at) {
        msc->retry_at = 0;
        result = msc->ready ? transfer(msc, RESET) : probe(msc);
    }
    if (result == AETHER_OK)
        return AETHER_OK;
    if (msc->ready && result != AETHER_CLOSED && msc->phase >= RESET &&
        msc->phase <= RESET_OUT_HOST) {
        if (!msc->reset_retried) {
            report(msc, AETHER_LOG_WARN, "retrying bulk transport reset",
                   result);
            msc->reset_retried = true;
            msc->retry_at =
                aether_clock(AETHER_CLOCK_MONOTONIC) + RESET_RETRY_NS;
            return AETHER_OK;
        }
        report(msc, AETHER_LOG_ERROR, "bulk transport reset failed", result);
    }
    finish(msc, result);
    return result;
}

static int submit(void *state, enum block_device_operation operation,
                  uint64_t sector, const void *data, uint32_t length,
                  void *context, block_device_complete complete) {
    struct msc *msc = state;
    if (!msc->ready || msc->failure != AETHER_OK)
        return AETHER_CLOSED;
    if (msc->command || msc->client.pending || msc->complete != NULL)
        return AETHER_BUSY;
    if (operation == BLOCK_DEVICE_WRITE && msc->block->info.readonly)
        return AETHER_DENIED;
    uint8_t cdb[16] = {0};
    uint8_t size = 16;
    if (operation == BLOCK_DEVICE_FLUSH) {
        cdb[0] = 0x35;
        size = 10;
        length = 0;
    } else {
        if (length == 0 || length > MSC_TRANSFER ||
            length % msc->physical_block != 0 ||
            sector % (msc->physical_block / 512U) != 0)
            return AETHER_INVALID;
        uint64_t block = sector / (msc->physical_block / 512U);
        uint32_t count = length / msc->physical_block;
        /* The 10-byte forms where they reach, as Linux sends USB disks: some
         * do not implement READ(16) and WRITE(16). */
        if (block + count - 1U <= UINT32_MAX && count <= UINT16_MAX) {
            cdb[0] = operation == BLOCK_DEVICE_READ ? 0x28 : 0x2a;
            put_be32(cdb + 2, (uint32_t)block);
            cdb[7] = (uint8_t)(count >> 8);
            cdb[8] = (uint8_t)count;
            size = 10;
        } else {
            cdb[0] = operation == BLOCK_DEVICE_READ ? 0x88 : 0x8a;
            put_be64(cdb + 2, block);
            put_be32(cdb + 10, count);
        }
        if (operation == BLOCK_DEVICE_WRITE)
            memcpy((void *)(msc->client.buffer.mapping + DATA_OFFSET), data,
                   length);
    }
    msc->request_length = length;
    msc->io_retried = false;
    msc->complete = complete;
    msc->context = context;
    int result =
        command(msc, cdb, size, length, operation != BLOCK_DEVICE_WRITE);
    if (result != AETHER_OK)
        msc->complete = NULL;
    return result;
}

static bool busy(const void *state) {
    const struct msc *msc = state;
    return msc->client.pending || msc->command || msc->done ||
           msc->retry_at != 0;
}

static void stop(void *state) {
    struct msc *msc = state;
    if (msc->complete != NULL)
        finish(msc, AETHER_CLOSED);
    usb_client_close(&msc->client);
    ufree(msc);
}

static int ready(const void *state) {
    const struct msc *msc = state;
    return msc->failure != AETHER_OK ? msc->failure
           : msc->ready              ? AETHER_OK
                                     : AETHER_BUSY;
}

static const struct block_device_ops operations = {
    .ready = ready, .submit = submit, .poll = poll, .busy = busy, .stop = stop};

int usb_msc_open(struct block_device *device, aether_handle_t endpoint) {
    struct msc *msc = ucalloc(1, sizeof(*msc));
    if (msc == NULL)
        return AETHER_NO_MEMORY;
    msc->block = device;
    int result = usb_client_open(&msc->client, endpoint);
    bool found = false;
    const struct usb_configuration *configuration = &msc->client.configuration;
    for (size_t i = 0;
         result == AETHER_OK && i < configuration->interface_count; ++i) {
        const struct usb_interface *interface = &configuration->interfaces[i];
        if (interface->class != 8 || interface->subclass != 6 ||
            interface->protocol != 0x50)
            continue;
        msc->interface = interface->number;
        for (size_t j = 0; j < interface->endpoint_count; ++j) {
            const struct usb_endpoint *ep =
                &configuration->endpoints[interface->first_endpoint + j];
            if (ep->type != USB_BULK)
                continue;
            if ((ep->address & USB_DIR_IN) != 0)
                msc->input = ep->address;
            else
                msc->output = ep->address;
        }
        found = msc->input != 0 && msc->output != 0;
        if (found)
            break;
        msc->input = msc->output = 0;
    }
    if (result == AETHER_OK && !found)
        result = AETHER_NOT_FOUND;
    if (result == AETHER_OK)
        result = transfer(msc, MAX_LUN);
    if (result != AETHER_OK) {
        stop(msc);
        return result;
    }
    device->state = msc;
    device->ops = &operations;
    device->cache_limit = BLOCK_CACHE_DEFAULT_BYTES;
    device->info =
        (struct block_device_info){.max_transfer = MSC_TRANSFER, .flush = true};
    return AETHER_OK;
}
