/*
 * f_ecm.c - CDC-ECM ethernet function for the u-boot composite gadget
 *
 * The Type-C port exposes a CDC-ACM console (f_acm, used by usbterm) and a
 * CDC-ECM network function at the same time.  The host gets an extra
 * network adapter; on the u-boot side a net device ("usb_ether") is
 * registered so tftpboot can fetch the kernel over the same cable.
 *
 * The ECM data path is adapted from drivers/usb/gadget/ether.c, the
 * composite glue follows f_acm.c.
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

#define ECM_RX_BUFSZ        2048
#define ECM_TX_BUFSZ        2048

#define ECM_STRING_CTRL_IDX 0
#define ECM_STRING_DATA_IDX 1
#define ECM_STRING_MAC_IDX  2

static char ecm_mac_string[13];

static struct usb_string ecm_string_defs[] = {
    { .s = "CDC ECM Control" },
    { .s = "CDC ECM Data" },
    { .s = ecm_mac_string },
    { },
};

static struct usb_gadget_strings ecm_string_table = {
    .language = 0x0409,
    .strings = ecm_string_defs,
};

static struct usb_gadget_strings *ecm_strings[] = {
    &ecm_string_table,
    NULL,
};

/* ---------------- descriptors ---------------- */

static struct usb_interface_assoc_descriptor ecm_iad = {
    .bLength = sizeof(ecm_iad),
    .bDescriptorType = USB_DT_INTERFACE_ASSOCIATION,
    .bInterfaceCount = 2,
    .bFunctionClass = USB_CLASS_COMM,
    .bFunctionSubClass = USB_CDC_SUBCLASS_ETHERNET,
    .bFunctionProtocol = USB_CDC_PROTO_NONE,
};

static struct usb_interface_descriptor ecm_control_intf = {
    .bLength = sizeof(ecm_control_intf),
    .bDescriptorType = USB_DT_INTERFACE,
    .bNumEndpoints = 1,
    .bInterfaceClass = USB_CLASS_COMM,
    .bInterfaceSubClass = USB_CDC_SUBCLASS_ETHERNET,
    .bInterfaceProtocol = USB_CDC_PROTO_NONE,
};

static const struct usb_cdc_header_desc ecm_header_desc = {
    .bLength = sizeof(ecm_header_desc),
    .bDescriptorType = USB_DT_CS_INTERFACE,
    .bDescriptorSubType = USB_CDC_HEADER_TYPE,
    .bcdCDC = __constant_cpu_to_le16(0x0110),
};

static struct usb_cdc_union_desc ecm_union_desc = {
    .bLength = sizeof(ecm_union_desc),
    .bDescriptorType = USB_DT_CS_INTERFACE,
    .bDescriptorSubType = USB_CDC_UNION_TYPE,
};

static struct usb_cdc_ether_desc ecm_ether_desc = {
    .bLength = sizeof(ecm_ether_desc),
    .bDescriptorType = USB_DT_CS_INTERFACE,
    .bDescriptorSubType = USB_CDC_ETHERNET_TYPE,
    .bmEthernetStatistics = __constant_cpu_to_le32(0),
    .wMaxSegmentSize = __constant_cpu_to_le16(ETH_FRAME_LEN),
    .wNumberMCFilters = __constant_cpu_to_le16(0),
    .bNumberPowerFilters = 0,
};

static struct usb_interface_descriptor ecm_data_nop_intf = {
    .bLength = sizeof(ecm_data_nop_intf),
    .bDescriptorType = USB_DT_INTERFACE,
    .bNumEndpoints = 0,
    .bInterfaceClass = USB_CLASS_CDC_DATA,
};

static struct usb_interface_descriptor ecm_data_intf = {
    .bLength = sizeof(ecm_data_intf),
    .bDescriptorType = USB_DT_INTERFACE,
    .bAlternateSetting = 1,
    .bNumEndpoints = 2,
    .bInterfaceClass = USB_CLASS_CDC_DATA,
};

static struct usb_endpoint_descriptor ecm_fs_notify_desc = {
    .bLength = USB_DT_ENDPOINT_SIZE,
    .bDescriptorType = USB_DT_ENDPOINT,
    .bEndpointAddress = USB_DIR_IN,
    .bmAttributes = USB_ENDPOINT_XFER_INT,
    .wMaxPacketSize = __constant_cpu_to_le16(16),
    .bInterval = 32,
};

static struct usb_endpoint_descriptor ecm_fs_in_desc = {
    .bLength = USB_DT_ENDPOINT_SIZE,
    .bDescriptorType = USB_DT_ENDPOINT,
    .bEndpointAddress = USB_DIR_IN,
    .bmAttributes = USB_ENDPOINT_XFER_BULK,
    .wMaxPacketSize = __constant_cpu_to_le16(64),
};

static struct usb_endpoint_descriptor ecm_fs_out_desc = {
    .bLength = USB_DT_ENDPOINT_SIZE,
    .bDescriptorType = USB_DT_ENDPOINT,
    .bEndpointAddress = USB_DIR_OUT,
    .bmAttributes = USB_ENDPOINT_XFER_BULK,
    .wMaxPacketSize = __constant_cpu_to_le16(64),
};

static struct usb_endpoint_descriptor ecm_hs_notify_desc = {
    .bLength = USB_DT_ENDPOINT_SIZE,
    .bDescriptorType = USB_DT_ENDPOINT,
    .bEndpointAddress = USB_DIR_IN,
    .bmAttributes = USB_ENDPOINT_XFER_INT,
    .wMaxPacketSize = __constant_cpu_to_le16(16),
    .bInterval = 16,
};

static struct usb_endpoint_descriptor ecm_hs_in_desc = {
    .bLength = USB_DT_ENDPOINT_SIZE,
    .bDescriptorType = USB_DT_ENDPOINT,
    .bEndpointAddress = USB_DIR_IN,
    .bmAttributes = USB_ENDPOINT_XFER_BULK,
    .wMaxPacketSize = __constant_cpu_to_le16(512),
};

static struct usb_endpoint_descriptor ecm_hs_out_desc = {
    .bLength = USB_DT_ENDPOINT_SIZE,
    .bDescriptorType = USB_DT_ENDPOINT,
    .bEndpointAddress = USB_DIR_OUT,
    .bmAttributes = USB_ENDPOINT_XFER_BULK,
    .wMaxPacketSize = __constant_cpu_to_le16(512),
};

static struct usb_descriptor_header *ecm_fs_function[] = {
    (struct usb_descriptor_header *)&ecm_iad,
    (struct usb_descriptor_header *)&ecm_control_intf,
    (struct usb_descriptor_header *)&ecm_header_desc,
    (struct usb_descriptor_header *)&ecm_union_desc,
    (struct usb_descriptor_header *)&ecm_ether_desc,
    (struct usb_descriptor_header *)&ecm_fs_notify_desc,
    (struct usb_descriptor_header *)&ecm_data_nop_intf,
    (struct usb_descriptor_header *)&ecm_data_intf,
    (struct usb_descriptor_header *)&ecm_fs_in_desc,
    (struct usb_descriptor_header *)&ecm_fs_out_desc,
    NULL,
};

static struct usb_descriptor_header *ecm_hs_function[] = {
    (struct usb_descriptor_header *)&ecm_iad,
    (struct usb_descriptor_header *)&ecm_control_intf,
    (struct usb_descriptor_header *)&ecm_header_desc,
    (struct usb_descriptor_header *)&ecm_union_desc,
    (struct usb_descriptor_header *)&ecm_ether_desc,
    (struct usb_descriptor_header *)&ecm_hs_notify_desc,
    (struct usb_descriptor_header *)&ecm_data_nop_intf,
    (struct usb_descriptor_header *)&ecm_data_intf,
    (struct usb_descriptor_header *)&ecm_hs_in_desc,
    (struct usb_descriptor_header *)&ecm_hs_out_desc,
    NULL,
};

/* ---------------- driver state ---------------- */

struct f_ecm {
    struct usb_function func;
    struct usb_ep *notify;
    struct usb_ep *in;
    struct usb_ep *out;
    int ctrl_id;
    int data_id;
};

#define func_to_ecm(f) container_of(f, struct f_ecm, func)

static struct f_ecm *ecm_cur;
static struct usb_request *ecm_rx_req;
static struct usb_request *ecm_tx_req;
static u8 ecm_rx_buf[ECM_RX_BUFSZ] __attribute__((aligned(64)));
static u8 ecm_tx_buf[ECM_TX_BUFSZ] __attribute__((aligned(64)));
static int ecm_rx_queued;
static int ecm_rx_ready;
static int ecm_rx_len;
static int ecm_tx_done;
static int ecm_link_up;
static struct eth_device ecm_netdev;
static int ecm_netdev_registered;

/* ---------------- data path ---------------- */

static void ecm_rx_complete(struct usb_ep *ep, struct usb_request *req)
{
    ecm_rx_queued = 0;

    if (req->status == 0 && req->actual > 0) {
        ecm_rx_len = req->actual;
        ecm_rx_ready = 1;
    }
}

static void ecm_tx_complete(struct usb_ep *ep, struct usb_request *req)
{
    ecm_tx_done = 1;
}

static int ecm_rx_submit(void)
{
    struct usb_request *req = ecm_rx_req;

    if (!ecm_cur || !req || !ecm_link_up || ecm_rx_queued)
        return -EINVAL;

    req->buf = ecm_rx_buf;
    req->length = ECM_RX_BUFSZ;
    req->complete = ecm_rx_complete;
    req->context = NULL;
    req->status = 0;

    if (usb_ep_queue(ecm_cur->out, req, GFP_ATOMIC))
        return -EIO;

    ecm_rx_queued = 1;
    return 0;
}

static int ecm_net_init(struct eth_device *netdev, bd_t *bd)
{
    unsigned long ts;

    if (!ecm_link_up) {
        ts = get_timer(0);
        while (!ecm_link_up && get_timer(ts) < 2000) {
            usb_gadget_handle_interrupts();
            udelay(100);
        }
    }

    if (!ecm_link_up) {
        printf("[ecm] host ECM interface is not up\n");
        return -1;
    }

    ecm_rx_ready = 0;
    if (!ecm_rx_queued)
        ecm_rx_submit();

    return 0;
}

static int ecm_net_send(struct eth_device *netdev, void *packet, int length)
{
    struct usb_request *req = ecm_tx_req;
    unsigned long ts;

    if (!ecm_cur || !req || !ecm_link_up)
        return -1;
    if (length > ECM_TX_BUFSZ)
        return -1;

    memcpy(ecm_tx_buf, packet, length);
    req->buf = ecm_tx_buf;
    req->length = length;
    req->zero = (length % ecm_cur->in->maxpacket) == 0;
    req->complete = ecm_tx_complete;
    req->context = NULL;
    req->status = 0;
    ecm_tx_done = 0;

    if (usb_ep_queue(ecm_cur->in, req, GFP_ATOMIC))
        return -1;

    ts = get_timer(0);
    while (!ecm_tx_done) {
        usb_gadget_handle_interrupts();
        if (get_timer(ts) > 1000)
            return -1;
        udelay(50);
    }

    return 0;
}

static int ecm_net_recv(struct eth_device *netdev)
{
    usb_gadget_handle_interrupts();

    if (ecm_rx_ready) {
        int len = ecm_rx_len;

        ecm_rx_ready = 0;
        net_process_received_packet(ecm_rx_buf, len);
        if (!ecm_rx_queued)
            ecm_rx_submit();
    }

    return 0;
}

static void ecm_net_halt(struct eth_device *netdev)
{
    ecm_rx_ready = 0;
}

/* ---------------- function ops ---------------- */

static int ecm_setup(struct usb_function *f, const struct usb_ctrlrequest *ctrl)
{
    struct f_ecm *e = func_to_ecm(f);
    struct usb_composite_dev *cdev = f->config->cdev;
    struct usb_request *req = cdev->req;
    int value = -EOPNOTSUPP;
    u16 w_index = le16_to_cpu(ctrl->wIndex);
    u16 w_length = le16_to_cpu(ctrl->wLength);

    switch ((ctrl->bRequestType << 8) | ctrl->bRequest) {
    case ((USB_DIR_OUT | USB_TYPE_CLASS | USB_RECIP_INTERFACE) << 8)
            | USB_CDC_SET_ETHERNET_PACKET_FILTER:
        if (w_index != e->ctrl_id)
            break;
        /* accept and ignore the packet filter */
        value = w_length;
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

static int ecm_set_alt(struct usb_function *f, unsigned intf, unsigned alt)
{
    struct f_ecm *e = func_to_ecm(f);
    struct usb_composite_dev *cdev = f->config->cdev;
    int status;

    if (intf == e->ctrl_id) {
        if (alt != 0)
            return -EINVAL;
        if (!e->notify)
            return 0;
        if (config_ep_by_speed(cdev->gadget, f, e->notify))
            return -EINVAL;
        status = usb_ep_enable(e->notify, e->notify->desc);
        if (status)
            return status;
        e->notify->driver_data = e;
        return 0;
    }

    if (intf == e->data_id) {
        if (alt == 0) {
            ecm_link_up = 0;
            if (e->in->driver_data) {
                usb_ep_disable(e->in);
                usb_ep_disable(e->out);
                e->in->driver_data = NULL;
                e->out->driver_data = NULL;
            }
            return 0;
        }

        if (alt != 1)
            return -EINVAL;

        if (config_ep_by_speed(cdev->gadget, f, e->in) ||
            config_ep_by_speed(cdev->gadget, f, e->out))
            return -EINVAL;

        status = usb_ep_enable(e->in, e->in->desc);
        if (status)
            return status;
        status = usb_ep_enable(e->out, e->out->desc);
        if (status) {
            usb_ep_disable(e->in);
            return status;
        }

        e->in->driver_data = e;
        e->out->driver_data = e;
        ecm_link_up = 1;
        ecm_rx_ready = 0;
        ecm_rx_queued = 0;
        ecm_rx_submit();
        return 0;
    }

    return -EINVAL;
}

static void ecm_disable(struct usb_function *f)
{
    struct f_ecm *e = func_to_ecm(f);

    ecm_link_up = 0;
    ecm_rx_ready = 0;

    if (e->in && e->in->driver_data) {
        usb_ep_disable(e->in);
        usb_ep_disable(e->out);
        e->in->driver_data = NULL;
        e->out->driver_data = NULL;
    }
    if (e->notify && e->notify->driver_data) {
        usb_ep_disable(e->notify);
        e->notify->driver_data = NULL;
    }
}

static int ecm_bind(struct usb_configuration *c, struct usb_function *f)
{
    struct usb_composite_dev *cdev = c->cdev;
    struct usb_gadget *gadget = cdev->gadget;
    struct f_ecm *e = func_to_ecm(f);
    struct usb_ep *ep;
    int status;

    status = usb_interface_id(c, f);
    if (status < 0)
        return status;
    e->ctrl_id = status;
    ecm_iad.bFirstInterface = status;
    ecm_control_intf.bInterfaceNumber = status;
    ecm_union_desc.bMasterInterface0 = status;

    status = usb_interface_id(c, f);
    if (status < 0)
        return status;
    e->data_id = status;
    ecm_data_nop_intf.bInterfaceNumber = status;
    ecm_data_intf.bInterfaceNumber = status;
    ecm_union_desc.bSlaveInterface0 = status;

    ep = usb_ep_autoconfig(gadget, &ecm_fs_notify_desc);
    if (!ep) {
        status = -ENODEV;
        goto fail;
    }
    e->notify = ep;
    ep->driver_data = cdev;

    ep = usb_ep_autoconfig(gadget, &ecm_fs_in_desc);
    if (!ep) {
        status = -ENODEV;
        goto fail;
    }
    e->in = ep;
    ep->driver_data = cdev;

    ep = usb_ep_autoconfig(gadget, &ecm_fs_out_desc);
    if (!ep) {
        status = -ENODEV;
        goto fail;
    }
    e->out = ep;
    ep->driver_data = cdev;

    if (gadget_is_dualspeed(gadget)) {
        ecm_hs_notify_desc.bEndpointAddress = ecm_fs_notify_desc.bEndpointAddress;
        ecm_hs_in_desc.bEndpointAddress = ecm_fs_in_desc.bEndpointAddress;
        ecm_hs_out_desc.bEndpointAddress = ecm_fs_out_desc.bEndpointAddress;
    }

    f->descriptors = usb_copy_descriptors(ecm_fs_function);
    if (!f->descriptors) {
        status = -ENOMEM;
        goto fail;
    }

    if (gadget_is_dualspeed(gadget)) {
        f->hs_descriptors = usb_copy_descriptors(ecm_hs_function);
        if (!f->hs_descriptors) {
            status = -ENOMEM;
            goto fail;
        }
    }

    ecm_rx_req = usb_ep_alloc_request(e->out, 0);
    ecm_tx_req = usb_ep_alloc_request(e->in, 0);
    if (!ecm_rx_req || !ecm_tx_req) {
        status = -ENOMEM;
        goto fail;
    }

    ecm_cur = e;
    INFO(cdev, "ecm: IN/%s OUT/%s NOTIFY/%s\n",
         e->in->name, e->out->name, e->notify->name);
    return 0;

fail:
    e->notify = NULL;
    e->in = NULL;
    e->out = NULL;
    return status;
}

static void ecm_unbind(struct usb_configuration *c, struct usb_function *f)
{
    struct f_ecm *e = func_to_ecm(f);

    if (gadget_is_dualspeed(c->cdev->gadget) && f->hs_descriptors)
        usb_free_descriptors(f->hs_descriptors);
    if (f->descriptors)
        usb_free_descriptors(f->descriptors);

    if (ecm_cur == e)
        ecm_cur = NULL;
    kfree(e);
}

static void ecm_mac_setup(const char *envname, u8 *mac, u8 default_last)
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

int ecm_bind_config(struct usb_configuration *c)
{
    struct usb_composite_dev *cdev = c->cdev;
    struct f_ecm *e;
    u8 host_mac[6];
    int status;

    if (ecm_string_defs[ECM_STRING_CTRL_IDX].id == 0) {
        status = usb_string_id(cdev);
        if (status < 0)
            return status;
        ecm_string_defs[ECM_STRING_CTRL_IDX].id = status;
        ecm_control_intf.iInterface = status;

        status = usb_string_id(cdev);
        if (status < 0)
            return status;
        ecm_string_defs[ECM_STRING_DATA_IDX].id = status;
        ecm_data_intf.iInterface = status;

        status = usb_string_id(cdev);
        if (status < 0)
            return status;
        ecm_string_defs[ECM_STRING_MAC_IDX].id = status;
        ecm_ether_desc.iMACAddress = status;
    }

    ecm_mac_setup("usbnet_hostaddr", host_mac, 0x02);
    snprintf(ecm_mac_string, sizeof(ecm_mac_string),
             "%02x%02x%02x%02x%02x%02x",
             host_mac[0], host_mac[1], host_mac[2],
             host_mac[3], host_mac[4], host_mac[5]);

    if (!ecm_netdev_registered) {
        memset(&ecm_netdev, 0, sizeof(ecm_netdev));
        strlcpy(ecm_netdev.name, "usb_ether", sizeof(ecm_netdev.name));
        ecm_netdev.init = ecm_net_init;
        ecm_netdev.send = ecm_net_send;
        ecm_netdev.recv = ecm_net_recv;
        ecm_netdev.halt = ecm_net_halt;
        ecm_mac_setup("usbnet_devaddr", ecm_netdev.enetaddr, 0x01);
        eth_register(&ecm_netdev);
        ecm_netdev_registered = 1;
    }

    e = kzalloc(sizeof(*e), GFP_KERNEL);
    if (!e)
        return -ENOMEM;

    e->func.name = "ecm";
    e->func.strings = ecm_strings;
    e->func.bind = ecm_bind;
    e->func.unbind = ecm_unbind;
    e->func.set_alt = ecm_set_alt;
    e->func.setup = ecm_setup;
    e->func.disable = ecm_disable;

    status = usb_add_function(c, &e->func);
    if (status)
        kfree(e);

    return status;
}
