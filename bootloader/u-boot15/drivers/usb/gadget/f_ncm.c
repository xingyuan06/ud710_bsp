/*
 * f_ncm.c - CDC-NCM ethernet function for the u-boot composite gadget
 *
 * Companion to the CDC-ACM console (f_acm.c): the host gets a standard
 * CDC-NCM network adapter (Windows 10/11 has an in-box NCM driver, Linux
 * has cdc_ncm) and u-boot gets a net device "usb_ether" so tftpboot can
 * fetch the kernel over the same USB cable.
 *
 * Only NTB16 (no CRC) is used, which is what the in-box Windows driver and
 * cdc_ncm negotiate by default.
 *
 * SPDX-License-Identifier: GPL-2.0+
 */
#include <common.h>
#include <malloc.h>
#include <net.h>
#include <usb_ether.h>
#include <linux/usb/ch9.h>
#include <linux/usb/cdc.h>
#include <linux/usb/gadget.h>
#include <linux/usb/composite.h>
#include <linux/usb/usb_uboot.h>
#include "gadget_chips.h"

#define NCM_NTB_MAX         16384
#define NCM_MAX_DATAGRAMS   32

#define NCM_STRING_CTRL_IDX 0
#define NCM_STRING_DATA_IDX 1
#define NCM_STRING_MAC_IDX  2

/* CDC NCM subclass definitions (not in this old cdc.h) */
#define NCM_SUBCLASS            0x0d
#define NCM_PROTO_NTB           0x01
#define NCM_NCM_TYPE            0x1a
#define NCM_NCAP_ETH_FILTER     (1 << 0)
#define NCM_NTB16_SUPPORTED     (1 << 0)
#define NCM_NDP16_NOCRC_SIGN    0x304d434e   /* NCM0 */
#define NCM_NDP16_CRC_SIGN      0x314d434e   /* NCM1 */
#define NCM_NTH16_SIGN          0x484d434e   /* NCMH */

struct ncm_desc {
    u8 bLength;
    u8 bDescriptorType;
    u8 bDescriptorSubType;
    u16 bcdNcmVersion;
    u8 bmNetworkCapabilities;
} __attribute__((packed));

struct ncm_nth16 {
    u32 dwSignature;
    u16 wHeaderLength;
    u16 wSequence;
    u16 wBlockLength;
    u16 wNdpIndex;
} __attribute__((packed));

struct ncm_dpe16 {
    u16 wDatagramIndex;
    u16 wDatagramLength;
} __attribute__((packed));

struct ncm_ndp16 {
    u32 dwSignature;
    u16 wLength;
    u16 wNextNdpIndex;
    struct ncm_dpe16 dpe16[0];
} __attribute__((packed));

struct ncm_ntb_parameters {
    u16 wLength;
    u16 bmNtbFormatsSupported;
    u32 dwNtbInMaxSize;
    u16 wNdpInDivisor;
    u16 wNdpInPayloadRemainder;
    u16 wNdpInAlignment;
    u16 wPadding1;
    u32 dwNtbOutMaxSize;
    u16 wNdpOutDivisor;
    u16 wNdpOutPayloadRemainder;
    u16 wNdpOutAlignment;
    u16 wNtbOutMaxDatagrams;
} __attribute__((packed));

static char ncm_mac_string[13];

static struct usb_string ncm_string_defs[] = {
    { .s = "CDC NCM Control" },
    { .s = "CDC NCM Data" },
    { .s = ncm_mac_string },
    { },
};

static struct usb_gadget_strings ncm_string_table = {
    .language = 0x0409,
    .strings = ncm_string_defs,
};

static struct usb_gadget_strings *ncm_strings[] = {
    &ncm_string_table,
    NULL,
};

static struct ncm_ntb_parameters ncm_ntb_params = {
    .wLength = sizeof(struct ncm_ntb_parameters),
    .bmNtbFormatsSupported = NCM_NTB16_SUPPORTED,
    .dwNtbInMaxSize = NCM_NTB_MAX,
    .wNdpInDivisor = 4,
    .wNdpInPayloadRemainder = 0,
    .wNdpInAlignment = 4,
    .dwNtbOutMaxSize = NCM_NTB_MAX,
    .wNdpOutDivisor = 4,
    .wNdpOutPayloadRemainder = 0,
    .wNdpOutAlignment = 4,
    .wNtbOutMaxDatagrams = NCM_MAX_DATAGRAMS,
};

/* ---------------- descriptors ---------------- */

static struct usb_interface_assoc_descriptor ncm_iad = {
    .bLength = sizeof(ncm_iad),
    .bDescriptorType = USB_DT_INTERFACE_ASSOCIATION,
    .bInterfaceCount = 2,
    .bFunctionClass = USB_CLASS_COMM,
    .bFunctionSubClass = NCM_SUBCLASS,
    .bFunctionProtocol = USB_CDC_PROTO_NONE,
};

static struct usb_interface_descriptor ncm_control_intf = {
    .bLength = sizeof(ncm_control_intf),
    .bDescriptorType = USB_DT_INTERFACE,
    .bNumEndpoints = 1,
    .bInterfaceClass = USB_CLASS_COMM,
    .bInterfaceSubClass = NCM_SUBCLASS,
    .bInterfaceProtocol = USB_CDC_PROTO_NONE,
};

static const struct usb_cdc_header_desc ncm_header_desc = {
    .bLength = sizeof(ncm_header_desc),
    .bDescriptorType = USB_DT_CS_INTERFACE,
    .bDescriptorSubType = USB_CDC_HEADER_TYPE,
    .bcdCDC = __constant_cpu_to_le16(0x0110),
};

static struct usb_cdc_union_desc ncm_union_desc = {
    .bLength = sizeof(ncm_union_desc),
    .bDescriptorType = USB_DT_CS_INTERFACE,
    .bDescriptorSubType = USB_CDC_UNION_TYPE,
};

static struct usb_cdc_ether_desc ncm_ether_desc = {
    .bLength = sizeof(ncm_ether_desc),
    .bDescriptorType = USB_DT_CS_INTERFACE,
    .bDescriptorSubType = USB_CDC_ETHERNET_TYPE,
    .bmEthernetStatistics = __constant_cpu_to_le32(0),
    .wMaxSegmentSize = __constant_cpu_to_le16(ETH_FRAME_LEN),
    .wNumberMCFilters = __constant_cpu_to_le16(0),
    .bNumberPowerFilters = 0,
};

static struct ncm_desc ncm_desc = {
    .bLength = sizeof(struct ncm_desc),
    .bDescriptorType = USB_DT_CS_INTERFACE,
    .bDescriptorSubType = NCM_NCM_TYPE,
    .bcdNcmVersion = __constant_cpu_to_le16(0x0100),
    .bmNetworkCapabilities = NCM_NCAP_ETH_FILTER,
};

static struct usb_interface_descriptor ncm_data_nop_intf = {
    .bLength = sizeof(ncm_data_nop_intf),
    .bDescriptorType = USB_DT_INTERFACE,
    .bNumEndpoints = 0,
    .bInterfaceClass = USB_CLASS_CDC_DATA,
    .bInterfaceSubClass = 0,
    .bInterfaceProtocol = NCM_PROTO_NTB,
};

static struct usb_interface_descriptor ncm_data_intf = {
    .bLength = sizeof(ncm_data_intf),
    .bDescriptorType = USB_DT_INTERFACE,
    .bAlternateSetting = 1,
    .bNumEndpoints = 2,
    .bInterfaceClass = USB_CLASS_CDC_DATA,
    .bInterfaceSubClass = 0,
    .bInterfaceProtocol = NCM_PROTO_NTB,
};

static struct usb_endpoint_descriptor ncm_fs_notify_desc = {
    .bLength = USB_DT_ENDPOINT_SIZE,
    .bDescriptorType = USB_DT_ENDPOINT,
    .bEndpointAddress = USB_DIR_IN,
    .bmAttributes = USB_ENDPOINT_XFER_INT,
    .wMaxPacketSize = __constant_cpu_to_le16(16),
    .bInterval = 32,
};

static struct usb_endpoint_descriptor ncm_fs_in_desc = {
    .bLength = USB_DT_ENDPOINT_SIZE,
    .bDescriptorType = USB_DT_ENDPOINT,
    .bEndpointAddress = USB_DIR_IN,
    .bmAttributes = USB_ENDPOINT_XFER_BULK,
    .wMaxPacketSize = __constant_cpu_to_le16(64),
};

static struct usb_endpoint_descriptor ncm_fs_out_desc = {
    .bLength = USB_DT_ENDPOINT_SIZE,
    .bDescriptorType = USB_DT_ENDPOINT,
    .bEndpointAddress = USB_DIR_OUT,
    .bmAttributes = USB_ENDPOINT_XFER_BULK,
    .wMaxPacketSize = __constant_cpu_to_le16(64),
};

static struct usb_endpoint_descriptor ncm_hs_notify_desc = {
    .bLength = USB_DT_ENDPOINT_SIZE,
    .bDescriptorType = USB_DT_ENDPOINT,
    .bEndpointAddress = USB_DIR_IN,
    .bmAttributes = USB_ENDPOINT_XFER_INT,
    .wMaxPacketSize = __constant_cpu_to_le16(16),
    .bInterval = 16,
};

static struct usb_endpoint_descriptor ncm_hs_in_desc = {
    .bLength = USB_DT_ENDPOINT_SIZE,
    .bDescriptorType = USB_DT_ENDPOINT,
    .bEndpointAddress = USB_DIR_IN,
    .bmAttributes = USB_ENDPOINT_XFER_BULK,
    .wMaxPacketSize = __constant_cpu_to_le16(512),
};

static struct usb_endpoint_descriptor ncm_hs_out_desc = {
    .bLength = USB_DT_ENDPOINT_SIZE,
    .bDescriptorType = USB_DT_ENDPOINT,
    .bEndpointAddress = USB_DIR_OUT,
    .bmAttributes = USB_ENDPOINT_XFER_BULK,
    .wMaxPacketSize = __constant_cpu_to_le16(512),
};

static struct usb_descriptor_header *ncm_fs_function[] = {
    (struct usb_descriptor_header *)&ncm_iad,
    (struct usb_descriptor_header *)&ncm_control_intf,
    (struct usb_descriptor_header *)&ncm_header_desc,
    (struct usb_descriptor_header *)&ncm_union_desc,
    (struct usb_descriptor_header *)&ncm_ether_desc,
    (struct usb_descriptor_header *)&ncm_desc,
    (struct usb_descriptor_header *)&ncm_fs_notify_desc,
    (struct usb_descriptor_header *)&ncm_data_nop_intf,
    (struct usb_descriptor_header *)&ncm_data_intf,
    (struct usb_descriptor_header *)&ncm_fs_in_desc,
    (struct usb_descriptor_header *)&ncm_fs_out_desc,
    NULL,
};

static struct usb_descriptor_header *ncm_hs_function[] = {
    (struct usb_descriptor_header *)&ncm_iad,
    (struct usb_descriptor_header *)&ncm_control_intf,
    (struct usb_descriptor_header *)&ncm_header_desc,
    (struct usb_descriptor_header *)&ncm_union_desc,
    (struct usb_descriptor_header *)&ncm_ether_desc,
    (struct usb_descriptor_header *)&ncm_desc,
    (struct usb_descriptor_header *)&ncm_hs_notify_desc,
    (struct usb_descriptor_header *)&ncm_data_nop_intf,
    (struct usb_descriptor_header *)&ncm_data_intf,
    (struct usb_descriptor_header *)&ncm_hs_in_desc,
    (struct usb_descriptor_header *)&ncm_hs_out_desc,
    NULL,
};

/* CDC NCM class requests */
#define NCM_GET_NTB_PARAMETERS      0x80
#define NCM_GET_NTB_FORMAT          0x83
#define NCM_SET_NTB_FORMAT          0x84
#define NCM_GET_NTB_INPUT_SIZE      0x85
#define NCM_SET_NTB_INPUT_SIZE      0x86
#define NCM_GET_CRC_MODE            0x89
#define NCM_SET_CRC_MODE            0x8a

/* ---------------- driver state ---------------- */

struct f_ncm {
    struct usb_function func;
    struct usb_ep *notify;
    struct usb_ep *in;
    struct usb_ep *out;
    int ctrl_id;
    int data_id;
};

#define func_to_ncm(f) container_of(f, struct f_ncm, func)

static struct f_ncm *ncm_cur;
static struct usb_request *ncm_rx_req;
static struct usb_request *ncm_tx_req;
static u8 ncm_rx_buf[NCM_NTB_MAX] __attribute__((aligned(64)));
static u8 ncm_tx_buf[NCM_NTB_MAX] __attribute__((aligned(64)));
static int ncm_rx_queued;
static int ncm_rx_ready;
static int ncm_rx_len;
static int ncm_tx_done;
static int ncm_link_up;
static u16 ncm_seq;
static struct usb_request *ncm_notify_req;
static u8 ncm_notify_buf[16] __attribute__((aligned(64)));
static int ncm_notify_after;
static struct eth_device ncm_netdev;
static int ncm_netdev_registered;

/* ---------------- data path ---------------- */

static void ncm_rx_complete(struct usb_ep *ep, struct usb_request *req)
{
    ncm_rx_queued = 0;

    if (req->status == 0 && req->actual > 0) {
        ncm_rx_len = req->actual;
        ncm_rx_ready = 1;
    }
}

static void ncm_tx_complete(struct usb_ep *ep, struct usb_request *req)
{
    ncm_tx_done = 1;
}

static int ncm_rx_submit(void)
{
    struct usb_request *req = ncm_rx_req;

    if (!ncm_cur || !req || !ncm_link_up || ncm_rx_queued)
        return -EINVAL;

    req->buf = ncm_rx_buf;
    req->length = NCM_NTB_MAX;
    req->complete = ncm_rx_complete;
    req->context = NULL;
    req->status = 0;

    if (usb_ep_queue(ncm_cur->out, req, GFP_ATOMIC))
        return -EIO;

    ncm_rx_queued = 1;
    return 0;
}

static int ncm_rx_parse(u8 *buf, int len)
{
    struct ncm_nth16 *nth = (struct ncm_nth16 *)buf;
    struct ncm_ndp16 *ndp;
    int ndp_off, i, frames = 0;

    if (len < (int)sizeof(*nth))
        return 0;
    if (le32_to_cpu(nth->dwSignature) != NCM_NTH16_SIGN)
        return 0;
    if (le16_to_cpu(nth->wHeaderLength) < sizeof(*nth))
        return 0;
    if (le16_to_cpu(nth->wBlockLength) > len)
        return 0;

    ndp_off = le16_to_cpu(nth->wNdpIndex);
    if (ndp_off < (int)sizeof(*nth) || ndp_off + (int)sizeof(*ndp) > len)
        return 0;

    ndp = (struct ncm_ndp16 *)(buf + ndp_off);
    if ((le32_to_cpu(ndp->dwSignature) & 0x00ffffff) !=
        (NCM_NDP16_NOCRC_SIGN & 0x00ffffff))
        return 0;

    for (i = 0; i < NCM_MAX_DATAGRAMS; i++) {
        u16 idx = le16_to_cpu(ndp->dpe16[i].wDatagramIndex);
        u16 dlen = le16_to_cpu(ndp->dpe16[i].wDatagramLength);

        if (idx == 0 || dlen == 0)
            break;
        if (idx + dlen > (u32)len)
            break;
        if (dlen < 14)
            continue;

        net_process_received_packet(buf + idx, dlen);
        frames++;
    }

    return frames;
}

static int ncm_net_init(struct eth_device *netdev, bd_t *bd)
{
    unsigned long ts;

    if (!ncm_link_up) {
        ts = get_timer(0);
        while (!ncm_link_up && get_timer(ts) < 2000) {
            usb_gadget_handle_interrupts();
            udelay(100);
        }
    }

    if (!ncm_link_up) {
        printf("[ncm] host NCM interface is not up\n");
        return -1;
    }

    ncm_rx_ready = 0;
    if (!ncm_rx_queued)
        ncm_rx_submit();

    return 0;
}

static int ncm_net_send(struct eth_device *netdev, void *packet, int length)
{
    struct usb_request *req = ncm_tx_req;
    struct ncm_nth16 *nth = (struct ncm_nth16 *)ncm_tx_buf;
    struct ncm_ndp16 *ndp;
    int dgram_off, block_len;
    unsigned long ts;

    if (!ncm_cur || !req || !ncm_link_up)
        return -1;
    if (length <= 0 || length > 1600)
        return -1;

    dgram_off = sizeof(struct ncm_nth16) + sizeof(struct ncm_ndp16) +
                2 * sizeof(struct ncm_dpe16);
    block_len = dgram_off + length;
    if (block_len > NCM_NTB_MAX)
        return -1;

    memset(ncm_tx_buf, 0, dgram_off);

    nth->dwSignature = cpu_to_le32(NCM_NTH16_SIGN);
    nth->wHeaderLength = cpu_to_le16(sizeof(*nth));
    nth->wSequence = cpu_to_le16(ncm_seq++);
    nth->wNdpIndex = cpu_to_le16(sizeof(*nth));

    ndp = (struct ncm_ndp16 *)(ncm_tx_buf + sizeof(*nth));
    ndp->dwSignature = cpu_to_le32(NCM_NDP16_NOCRC_SIGN);
    ndp->wLength = cpu_to_le16(sizeof(*ndp) + 2 * sizeof(struct ncm_dpe16));
    ndp->wNextNdpIndex = 0;
    ndp->dpe16[0].wDatagramIndex = cpu_to_le16(dgram_off);
    ndp->dpe16[0].wDatagramLength = cpu_to_le16(length);
    ndp->dpe16[1].wDatagramIndex = 0;
    ndp->dpe16[1].wDatagramLength = 0;

    memcpy(ncm_tx_buf + dgram_off, packet, length);

    block_len = (block_len + 3) & ~3;
    nth->wBlockLength = cpu_to_le16(block_len);

    req->buf = ncm_tx_buf;
    req->length = block_len;
    req->zero = 0;
    req->complete = ncm_tx_complete;
    req->context = NULL;
    req->status = 0;
    ncm_tx_done = 0;

    if (usb_ep_queue(ncm_cur->in, req, GFP_ATOMIC))
        return -1;

    ts = get_timer(0);
    while (!ncm_tx_done) {
        usb_gadget_handle_interrupts();
        if (get_timer(ts) > 1000)
            return -1;
        udelay(50);
    }

    return 0;
}

static int ncm_net_recv(struct eth_device *netdev)
{
    usb_gadget_handle_interrupts();

    if (ncm_rx_ready) {
        int len = ncm_rx_len;

        ncm_rx_ready = 0;
        ncm_rx_parse(ncm_rx_buf, len);
        if (!ncm_rx_queued)
            ncm_rx_submit();
    }

    return 0;
}

static void ncm_net_halt(struct eth_device *netdev)
{
    ncm_rx_ready = 0;
}

/* ---------------- link notifications ---------------- */

static void ncm_notify_connect(int connected);

static void ncm_notify_complete(struct usb_ep *ep, struct usb_request *req)
{
    if (ncm_notify_after) {
        ncm_notify_after = 0;
        ncm_notify_connect(1);
    }
}

static void ncm_notify_connect(int connected)
{
    struct usb_request *req = ncm_notify_req;
    struct usb_cdc_notification *ev = (struct usb_cdc_notification *)ncm_notify_buf;

    if (!ncm_cur || !req || !ncm_cur->notify || !ncm_cur->notify->driver_data)
        return;

    memset(ncm_notify_buf, 0, sizeof(struct usb_cdc_notification));
    ev->bmRequestType = 0xA1;
    ev->bNotificationType = USB_CDC_NOTIFY_NETWORK_CONNECTION;
    ev->wValue = cpu_to_le16(connected ? 1 : 0);
    ev->wIndex = cpu_to_le16(ncm_cur->ctrl_id);
    ev->wLength = 0;

    req->buf = ncm_notify_buf;
    req->length = sizeof(struct usb_cdc_notification);
    req->complete = NULL;
    req->context = NULL;
    req->status = 0;
    usb_ep_queue(ncm_cur->notify, req, GFP_ATOMIC);
}

static void ncm_link_change(int up)
{
    struct usb_request *req = ncm_notify_req;
    struct usb_cdc_notification *ev = (struct usb_cdc_notification *)ncm_notify_buf;
    u32 speed;

    if (!ncm_cur || !req || !ncm_cur->notify || !ncm_cur->notify->driver_data)
        return;

    if (!up) {
        ncm_notify_after = 0;
        ncm_notify_connect(0);
        return;
    }

    speed = (ncm_cur->notify->driver_data && ncm_cur->notify->maxpacket > 64) ?
            480000000 : 12000000;

    memset(ncm_notify_buf, 0, sizeof(ncm_notify_buf));
    ev->bmRequestType = 0xA1;
    ev->bNotificationType = USB_CDC_NOTIFY_SPEED_CHANGE;
    ev->wValue = 0;
    ev->wIndex = cpu_to_le16(ncm_cur->ctrl_id);
    ev->wLength = cpu_to_le16(8);
    *(u32 *)(ncm_notify_buf + sizeof(struct usb_cdc_notification)) = speed;
    *(u32 *)(ncm_notify_buf + sizeof(struct usb_cdc_notification) + 4) = speed;

    req->buf = ncm_notify_buf;
    req->length = sizeof(ncm_notify_buf);
    req->complete = ncm_notify_complete;
    req->context = NULL;
    req->status = 0;
    ncm_notify_after = 1;
    usb_ep_queue(ncm_cur->notify, req, GFP_ATOMIC);
}

/* ---------------- function ops ---------------- */

static int ncm_setup(struct usb_function *f, const struct usb_ctrlrequest *ctrl)
{
    struct f_ncm *n = func_to_ncm(f);
    struct usb_composite_dev *cdev = f->config->cdev;
    struct usb_request *req = cdev->req;
    int value = -EOPNOTSUPP;
    u16 w_index = le16_to_cpu(ctrl->wIndex);
    u16 w_value = le16_to_cpu(ctrl->wValue);
    u16 w_length = le16_to_cpu(ctrl->wLength);

    switch ((ctrl->bRequestType << 8) | ctrl->bRequest) {
    case ((USB_DIR_OUT | USB_TYPE_CLASS | USB_RECIP_INTERFACE) << 8)
            | USB_CDC_SET_ETHERNET_PACKET_FILTER:
        if (w_length != 0 || w_index != n->ctrl_id)
            break;
        value = 0;
        break;

    case ((USB_DIR_IN | USB_TYPE_CLASS | USB_RECIP_INTERFACE) << 8)
            | NCM_GET_NTB_PARAMETERS:
        if (w_length == 0 || w_index != n->ctrl_id)
            break;
        value = (w_length > sizeof(ncm_ntb_params)) ?
                sizeof(ncm_ntb_params) : w_length;
        memcpy(req->buf, &ncm_ntb_params, value);
        break;

    case ((USB_DIR_IN | USB_TYPE_CLASS | USB_RECIP_INTERFACE) << 8)
            | NCM_GET_NTB_INPUT_SIZE:
        if (w_length < 4 || w_index != n->ctrl_id)
            break;
        *(u32 *)req->buf = cpu_to_le32(NCM_NTB_MAX);
        value = 4;
        break;

    case ((USB_DIR_OUT | USB_TYPE_CLASS | USB_RECIP_INTERFACE) << 8)
            | NCM_SET_NTB_INPUT_SIZE:
        if (w_length != 4 || w_index != n->ctrl_id)
            break;
        value = 4;
        break;

    case ((USB_DIR_IN | USB_TYPE_CLASS | USB_RECIP_INTERFACE) << 8)
            | NCM_GET_NTB_FORMAT:
        if (w_length < 2 || w_index != n->ctrl_id)
            break;
        *(u16 *)req->buf = 0;
        value = 2;
        break;

    case ((USB_DIR_OUT | USB_TYPE_CLASS | USB_RECIP_INTERFACE) << 8)
            | NCM_SET_NTB_FORMAT:
        if (w_length != 0 || w_index != n->ctrl_id || w_value != 0)
            break;
        value = 0;
        break;

    case ((USB_DIR_IN | USB_TYPE_CLASS | USB_RECIP_INTERFACE) << 8)
            | NCM_GET_CRC_MODE:
        if (w_length < 2 || w_index != n->ctrl_id)
            break;
        *(u16 *)req->buf = 0;
        value = 2;
        break;

    case ((USB_DIR_OUT | USB_TYPE_CLASS | USB_RECIP_INTERFACE) << 8)
            | NCM_SET_CRC_MODE:
        if (w_length != 0 || w_index != n->ctrl_id || w_value != 0)
            break;
        value = 0;
        break;

    default:
        break;
    }

    if (value >= 0) {
        req->zero = 0;
        req->length = value;
        value = usb_ep_queue(cdev->gadget->ep0, req, GFP_ATOMIC);
    }

    return value;
}

static int ncm_set_alt(struct usb_function *f, unsigned intf, unsigned alt)
{
    struct f_ncm *n = func_to_ncm(f);
    struct usb_composite_dev *cdev = f->config->cdev;
    int status;

    if (intf == n->ctrl_id) {
        if (alt != 0)
            return -EINVAL;
        if (!n->notify)
            return 0;
        if (config_ep_by_speed(cdev->gadget, f, n->notify))
            return -EINVAL;
        status = usb_ep_enable(n->notify, n->notify->desc);
        if (status)
            return status;
        n->notify->driver_data = n;
        return 0;
    }

    if (intf == n->data_id) {
        if (alt == 0) {
            ncm_link_up = 0;
            ncm_link_change(0);
            if (n->in->driver_data) {
                usb_ep_disable(n->in);
                usb_ep_disable(n->out);
                n->in->driver_data = NULL;
                n->out->driver_data = NULL;
            }
            return 0;
        }

        if (alt != 1)
            return -EINVAL;

        if (config_ep_by_speed(cdev->gadget, f, n->in) ||
            config_ep_by_speed(cdev->gadget, f, n->out))
            return -EINVAL;

        status = usb_ep_enable(n->in, n->in->desc);
        if (status)
            return status;
        status = usb_ep_enable(n->out, n->out->desc);
        if (status) {
            usb_ep_disable(n->in);
            return status;
        }

        n->in->driver_data = n;
        n->out->driver_data = n;
        ncm_link_up = 1;
        ncm_rx_ready = 0;
        ncm_rx_queued = 0;
        ncm_rx_submit();
        ncm_link_change(1);
        return 0;
    }

    return -EINVAL;
}

static void ncm_disable(struct usb_function *f)
{
    struct f_ncm *n = func_to_ncm(f);

    ncm_link_up = 0;
    ncm_rx_ready = 0;

    if (n->in && n->in->driver_data) {
        usb_ep_disable(n->in);
        usb_ep_disable(n->out);
        n->in->driver_data = NULL;
        n->out->driver_data = NULL;
    }
    if (n->notify && n->notify->driver_data) {
        usb_ep_disable(n->notify);
        n->notify->driver_data = NULL;
    }
}

static int ncm_bind(struct usb_configuration *c, struct usb_function *f)
{
    struct usb_composite_dev *cdev = c->cdev;
    struct usb_gadget *gadget = cdev->gadget;
    struct f_ncm *n = func_to_ncm(f);
    struct usb_ep *ep;
    int status;

    status = usb_interface_id(c, f);
    if (status < 0)
        return status;
    n->ctrl_id = status;
    ncm_iad.bFirstInterface = status;
    ncm_control_intf.bInterfaceNumber = status;
    ncm_union_desc.bMasterInterface0 = status;

    status = usb_interface_id(c, f);
    if (status < 0)
        return status;
    n->data_id = status;
    ncm_data_nop_intf.bInterfaceNumber = status;
    ncm_data_intf.bInterfaceNumber = status;
    ncm_union_desc.bSlaveInterface0 = status;

    ep = usb_ep_autoconfig(gadget, &ncm_fs_notify_desc);
    if (!ep) {
        status = -ENODEV;
        goto fail;
    }
    n->notify = ep;
    ep->driver_data = cdev;

    ep = usb_ep_autoconfig(gadget, &ncm_fs_in_desc);
    if (!ep) {
        status = -ENODEV;
        goto fail;
    }
    n->in = ep;
    ep->driver_data = cdev;

    ep = usb_ep_autoconfig(gadget, &ncm_fs_out_desc);
    if (!ep) {
        status = -ENODEV;
        goto fail;
    }
    n->out = ep;
    ep->driver_data = cdev;

    if (gadget_is_dualspeed(gadget)) {
        ncm_hs_notify_desc.bEndpointAddress = ncm_fs_notify_desc.bEndpointAddress;
        ncm_hs_in_desc.bEndpointAddress = ncm_fs_in_desc.bEndpointAddress;
        ncm_hs_out_desc.bEndpointAddress = ncm_fs_out_desc.bEndpointAddress;
    }

    f->descriptors = usb_copy_descriptors(ncm_fs_function);
    if (!f->descriptors) {
        status = -ENOMEM;
        goto fail;
    }

    if (gadget_is_dualspeed(gadget)) {
        f->hs_descriptors = usb_copy_descriptors(ncm_hs_function);
        if (!f->hs_descriptors) {
            status = -ENOMEM;
            goto fail;
        }
    }

    ncm_rx_req = usb_ep_alloc_request(n->out, 0);
    ncm_tx_req = usb_ep_alloc_request(n->in, 0);
    ncm_notify_req = usb_ep_alloc_request(n->notify, 0);
    if (!ncm_rx_req || !ncm_tx_req || !ncm_notify_req) {
        status = -ENOMEM;
        goto fail;
    }

    ncm_cur = n;
    INFO(cdev, "ncm: IN/%s OUT/%s NOTIFY/%s\n",
         n->in->name, n->out->name, n->notify->name);
    return 0;

fail:
    n->notify = NULL;
    n->in = NULL;
    n->out = NULL;
    return status;
}

static void ncm_unbind(struct usb_configuration *c, struct usb_function *f)
{
    struct f_ncm *n = func_to_ncm(f);

    if (gadget_is_dualspeed(c->cdev->gadget) && f->hs_descriptors)
        usb_free_descriptors(f->hs_descriptors);
    if (f->descriptors)
        usb_free_descriptors(f->descriptors);

    if (ncm_cur == n)
        ncm_cur = NULL;
    kfree(n);
}

static void ncm_mac_setup(const char *envname, u8 *mac, u8 default_last)
{
    const char *s = getenv(envname);

    if (s && strlen(s) >= 17) {
        eth_parse_enetaddr(s, mac);
        return;
    }

    mac[0] = 0x02;
    mac[1] = 0x00;
    mac[2] = 0x00;
    mac[3] = 0x00;
    mac[4] = 0x00;
    mac[5] = default_last;
}

int ncm_bind_config(struct usb_configuration *c)
{
    struct usb_composite_dev *cdev = c->cdev;
    struct f_ncm *n;
    u8 host_mac[6];
    int status;

    if (ncm_string_defs[NCM_STRING_CTRL_IDX].id == 0) {
        status = usb_string_id(cdev);
        if (status < 0)
            return status;
        ncm_string_defs[NCM_STRING_CTRL_IDX].id = status;
        ncm_control_intf.iInterface = status;

        status = usb_string_id(cdev);
        if (status < 0)
            return status;
        ncm_string_defs[NCM_STRING_DATA_IDX].id = status;
        ncm_data_intf.iInterface = status;

        status = usb_string_id(cdev);
        if (status < 0)
            return status;
        ncm_string_defs[NCM_STRING_MAC_IDX].id = status;
        ncm_ether_desc.iMACAddress = status;
    }

    ncm_mac_setup("usbnet_hostaddr", host_mac, 0x02);
    snprintf(ncm_mac_string, sizeof(ncm_mac_string),
             "%02x%02x%02x%02x%02x%02x",
             host_mac[0], host_mac[1], host_mac[2],
             host_mac[3], host_mac[4], host_mac[5]);

    if (!ncm_netdev_registered) {
        memset(&ncm_netdev, 0, sizeof(ncm_netdev));
        strlcpy(ncm_netdev.name, "usb_ether", sizeof(ncm_netdev.name));
        ncm_netdev.init = ncm_net_init;
        ncm_netdev.send = ncm_net_send;
        ncm_netdev.recv = ncm_net_recv;
        ncm_netdev.halt = ncm_net_halt;
        ncm_mac_setup("usbnet_devaddr", ncm_netdev.enetaddr, 0x01);
        eth_register(&ncm_netdev);
        ncm_netdev_registered = 1;
    }

    n = kzalloc(sizeof(*n), GFP_KERNEL);
    if (!n)
        return -ENOMEM;

    n->func.name = "ncm";
    n->func.strings = ncm_strings;
    n->func.bind = ncm_bind;
    n->func.unbind = ncm_unbind;
    n->func.set_alt = ncm_set_alt;
    n->func.setup = ncm_setup;
    n->func.disable = ncm_disable;

    status = usb_add_function(c, &n->func);
    if (status)
        kfree(n);

    return status;
}
