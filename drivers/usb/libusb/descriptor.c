#include <aether/string.h>
#include <aether/umalloc.h>
#include <aether/usb.h>

uint16_t usb_get_le16(const void *bytes) {
    const uint8_t *p = bytes;
    return (uint16_t)((uint16_t)p[0] | (uint16_t)p[1] << 8);
}

uint32_t usb_get_le32(const void *bytes) {
    const uint8_t *p = bytes;
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 |
           (uint32_t)p[3] << 24;
}

void usb_put_le16(void *bytes, uint16_t value) {
    uint8_t *p = bytes;
    p[0] = (uint8_t)value;
    p[1] = (uint8_t)(value >> 8);
}

void usb_put_le32(void *bytes, uint32_t value) {
    uint8_t *p = bytes;
    for (unsigned int i = 0; i < 4; ++i)
        p[i] = (uint8_t)(value >> (i * 8U));
}

void usb_setup_encode(void *bytes, const struct usb_setup *setup) {
    uint8_t *p = bytes;
    p[0] = setup->request_type;
    p[1] = setup->request;
    usb_put_le16(p + 2, setup->value);
    usb_put_le16(p + 4, setup->index);
    usb_put_le16(p + 6, setup->length);
}

int usb_parse_identity(const void *data, size_t length, uint8_t speed,
                       struct usb_identity *identity) {
    if (data == NULL || identity == NULL || length < 18 ||
        speed < USB_SPEED_LOW || speed > USB_SPEED_SUPER_PLUS)
        return AETHER_INVALID;
    const uint8_t *p = data;
    if (p[0] != 18 || p[1] != USB_DESC_DEVICE || p[17] == 0)
        return AETHER_INVALID;
    uint16_t packet = p[7];
    if (speed >= USB_SPEED_SUPER) {
        if (packet != 9)
            return AETHER_INVALID;
        packet = 512;
    } else if (speed == USB_SPEED_HIGH  ? packet != 64
               : speed == USB_SPEED_LOW ? packet != 8
                                        : packet != 8 && packet != 16 &&
                                              packet != 32 && packet != 64) {
        return AETHER_INVALID;
    }
    *identity = (struct usb_identity){.vendor = usb_get_le16(p + 8),
                                      .product = usb_get_le16(p + 10),
                                      .revision = usb_get_le16(p + 12),
                                      .usb_version = usb_get_le16(p + 2),
                                      .class = p[4],
                                      .subclass = p[5],
                                      .protocol = p[6],
                                      .configurations = p[17],
                                      .ep0_packet = packet};
    return AETHER_OK;
}

static int endpoint_parse(const uint8_t *p, uint8_t speed,
                          struct usb_endpoint *endpoint) {
    uint8_t type = p[3] & 3U;
    uint16_t raw = usb_get_le16(p + 4);
    uint16_t packet = raw & 0x7ffU;
    uint8_t transactions = (uint8_t)((raw >> 11) & 3U);
    if ((p[2] & 0x70U) != 0 || (p[2] & USB_ENDPOINT_NUMBER) == 0 ||
        type == USB_CONTROL || packet == 0 || (raw & 0xe000U) != 0 ||
        transactions == 3 ||
        (transactions != 0 && (speed != USB_SPEED_HIGH || type == USB_BULK)))
        return AETHER_INVALID;
    if ((speed == USB_SPEED_LOW && (type != USB_INTERRUPT || packet > 8)) ||
        (speed == USB_SPEED_FULL &&
         packet > (type == USB_ISOCHRONOUS ? 1023 : 64)) ||
        (speed == USB_SPEED_HIGH && packet > (type == USB_BULK ? 512 : 1024)) ||
        (speed >= USB_SPEED_SUPER && packet > 1024))
        return AETHER_INVALID;
    if ((type == USB_INTERRUPT || type == USB_ISOCHRONOUS) &&
        (p[6] == 0 ||
         ((speed >= USB_SPEED_HIGH || type == USB_ISOCHRONOUS) && p[6] > 16)))
        return AETHER_INVALID;
    *endpoint = (struct usb_endpoint){.address = p[2],
                                      .type = type,
                                      .interval = p[6],
                                      .max_packet = packet,
                                      .burst = transactions};
    return AETHER_OK;
}

static int parse_configuration_body(const void *data, size_t total,
                                    uint8_t speed,
                                    struct usb_configuration *configuration) {
    const uint8_t *p = data;
    struct usb_interface *interface = NULL;
    uint8_t expected = 0;
    uint32_t used = 0;
    bool active = false, companion = false, seen_interface = false;
    for (size_t offset = 9; offset < total;) {
        if (total - offset < 2)
            return AETHER_INVALID;
        p = (const uint8_t *)data + offset;
        if (p[0] < 2 || p[0] > total - offset)
            return AETHER_INVALID;
        if (companion && p[1] != USB_DESC_SS_COMPANION)
            return AETHER_INVALID;
        if (p[1] == USB_DESC_INTERFACE) {
            if (p[0] < 9 || (active && interface->endpoint_count != expected))
                return AETHER_INVALID;
            seen_interface = true;
            active = p[3] == 0;
            interface = NULL;
            if (active) {
                if (configuration->interface_count ==
                    ((const uint8_t *)data)[4])
                    return AETHER_LIMIT;
                for (uint8_t i = 0; i < configuration->interface_count; ++i)
                    if (configuration->interfaces[i].number == p[2])
                        return AETHER_INVALID;
                interface = &configuration
                                 ->interfaces[configuration->interface_count++];
                *interface = (struct usb_interface){
                    .number = p[2],
                    .class = p[5],
                    .subclass = p[6],
                    .protocol = p[7],
                    .first_endpoint = configuration->endpoint_count};
                expected = p[4];
            }
        } else if (p[1] == USB_DESC_ENDPOINT) {
            if (p[0] < 7 || !seen_interface)
                return AETHER_INVALID;
            if (active) {
                if (interface == NULL ||
                    interface->endpoint_count >= expected ||
                    configuration->endpoint_count == USB_MAX_ENDPOINTS)
                    return AETHER_INVALID;
                struct usb_endpoint *endpoint =
                    &configuration->endpoints[configuration->endpoint_count];
                int result = endpoint_parse(p, speed, endpoint);
                if (result != AETHER_OK)
                    return result;
                uint32_t bit = UINT32_C(1) << ((p[2] & 15U) * 2U + (p[2] >> 7));
                if ((used & bit) != 0)
                    return AETHER_INVALID;
                used |= bit;
                endpoint->interface = interface->number;
                ++configuration->endpoint_count;
                ++interface->endpoint_count;
                companion = speed >= USB_SPEED_SUPER;
            }
        } else if (p[1] == USB_DESC_SS_COMPANION && active) {
            if (!companion || p[0] < 6 || p[2] > 15)
                return AETHER_INVALID;
            struct usb_endpoint *endpoint =
                &configuration->endpoints[configuration->endpoint_count - 1U];
            if ((endpoint->type == USB_BULK && (p[3] & 0xe0U) != 0) ||
                (endpoint->type == USB_INTERRUPT && p[3] != 0) ||
                (endpoint->type == USB_ISOCHRONOUS && p[3] > 2))
                return AETHER_INVALID;
            endpoint->burst = p[2];
            endpoint->mult = endpoint->type == USB_ISOCHRONOUS ? p[3] : 0;
            endpoint->bytes_per_interval = usb_get_le16(p + 4);
            if (endpoint->type != USB_BULK &&
                (endpoint->bytes_per_interval == 0 ||
                 endpoint->bytes_per_interval >
                     endpoint->max_packet * (uint32_t)(endpoint->burst + 1U) *
                         (endpoint->mult + 1U)))
                return AETHER_INVALID;
            companion = false;
        } else if (p[1] == USB_DESC_CONFIGURATION || p[1] == USB_DESC_DEVICE) {
            return AETHER_INVALID;
        }
        offset += p[0];
    }
    if (companion || (active && interface->endpoint_count != expected) ||
        configuration->interface_count != ((const uint8_t *)data)[4])
        return AETHER_INVALID;
    return AETHER_OK;
}

int usb_parse_configuration(const void *data, size_t length, uint8_t speed,
                            struct usb_configuration *configuration) {
    if (data == NULL || configuration == NULL || length < 9 ||
        speed < USB_SPEED_LOW || speed > USB_SPEED_SUPER_PLUS)
        return AETHER_INVALID;
    const uint8_t *p = data;
    size_t total = usb_get_le16(p + 2);
    if (p[0] != 9 || p[1] != USB_DESC_CONFIGURATION || p[5] == 0 ||
        (p[7] & 0x80U) == 0 || total < 9 || total > length ||
        total > USB_MAX_CONFIGURATION || p[4] == 0)
        return AETHER_INVALID;
    struct usb_configuration parsed = {
        .value = p[5],
        .attributes = p[7],
        .total_length = (uint16_t)total,
        .max_power_ma =
            (uint16_t)(p[8] * (speed >= USB_SPEED_SUPER ? 8U : 2U))};
    parsed.interfaces = ucalloc(p[4], sizeof(*parsed.interfaces));
    parsed.endpoints = ucalloc(USB_MAX_ENDPOINTS, sizeof(*parsed.endpoints));
    if (parsed.interfaces == NULL || parsed.endpoints == NULL) {
        usb_configuration_destroy(&parsed);
        return AETHER_NO_MEMORY;
    }
    int result = parse_configuration_body(data, total, speed, &parsed);
    if (result != AETHER_OK) {
        usb_configuration_destroy(&parsed);
        return result;
    }
    *configuration = parsed;
    return AETHER_OK;
}

void usb_configuration_destroy(struct usb_configuration *configuration) {
    ufree(configuration->interfaces);
    ufree(configuration->endpoints);
    *configuration = (struct usb_configuration){0};
}

int usb_transfer_validate(const struct usb_transfer *transfer) {
    if (transfer == NULL || transfer->complete == NULL ||
        transfer->type > USB_INTERRUPT || (transfer->endpoint & 0x70U) != 0 ||
        (transfer->flags & ~USB_SHORT_OK) != 0 ||
        transfer->length > USB_MAX_TRANSFER || transfer->timeout_ms == 0 ||
        transfer->timeout_ms > 60000)
        return AETHER_INVALID;
    if (transfer->type == USB_CONTROL) {
        if (transfer->endpoint != 0 ||
            transfer->setup.length != transfer->length)
            return AETHER_INVALID;
    } else if ((transfer->endpoint & USB_ENDPOINT_NUMBER) == 0) {
        return AETHER_INVALID;
    }
    if (transfer->length != 0 &&
        (transfer->buffer == NULL || transfer->buffer->memory == 0 ||
         transfer->offset > transfer->buffer->size ||
         transfer->length > transfer->buffer->size - transfer->offset))
        return AETHER_INVALID;
    return AETHER_OK;
}
