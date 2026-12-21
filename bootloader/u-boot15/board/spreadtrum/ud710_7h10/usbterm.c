/*
 * usbterm.c - U-Boot console over USB CDC-ACM (Type-C virtual serial port)
 *
 * Boot mode "usbterm":
 *   - initialise the DWC3 device controller and the gadget serial
 *     composite (CDC-ACM) that already exists in this BSP,
 *   - register a u-boot stdio device named "usbterm",
 *   - attach stdin/stdout/stderr to it.
 *
 * The normal console (serial + LCD mirror) is left untouched until the
 * switch, so early messages still show up on the LCD.
 *
 * SPDX-License-Identifier: GPL-2.0+
 */

#include <common.h>
#include <stdio_dev.h>
#include <watchdog.h>
#include <boot_mode.h>
#include <linux/usb/ch9.h>
#include <linux/usb/usb_uboot.h>

extern int usb_serial_init(void);
extern int gs_open(void);
extern int gs_read(const unsigned char *buf, int *count);
extern int gs_write(const unsigned char *buf, int count);
extern int usb_is_configured(void);
extern int usb_is_port_open(void);
extern int usbterm_usb_inited;

extern char lcd_is_enabled;
extern int drv_lcd_init(void);
extern void lcd_enable(void);
extern void lcd_printf(const char *fmt, ...);
extern void set_backlight(uint32_t value);
extern void lcd_clear(void);
extern void lcd_position_cursor(unsigned col, unsigned row);

#define USBTERM_RX_SIZE		512

static struct stdio_dev usbterm_dev;
static unsigned char usbterm_rx[USBTERM_RX_SIZE];
static int usbterm_rx_head;
static int usbterm_rx_tail;
static int usbterm_ready;	/* gadget configured and gs_open() done */

static void usbterm_pump(void)
{
	usb_gadget_handle_interrupts();
}

static void usbterm_try_open(void)
{
	if (usbterm_ready)
		return;

	usbterm_pump();
	if (usb_is_configured()) {
		gs_open();
		usbterm_ready = 1;
	}
}

static int usbterm_rx_avail(void)
{
	int n;

	if (usbterm_rx_head < usbterm_rx_tail)
		return 1;

	usbterm_try_open();
	if (!usbterm_ready)
		return 0;

	usbterm_pump();
	n = USBTERM_RX_SIZE;
	if (gs_read(usbterm_rx, &n) && n > 0) {
		usbterm_rx_head = 0;
		usbterm_rx_tail = n;
		return 1;
	}

	return 0;
}

static int usbterm_tstc(struct stdio_dev *dev)
{
	return usbterm_rx_avail();
}

static int usbterm_getc(struct stdio_dev *dev)
{
	while (!usbterm_rx_avail())
		WATCHDOG_RESET();

	return usbterm_rx[usbterm_rx_head++];
}

static void usbterm_putc(struct stdio_dev *dev, const char c)
{
	int guard = 0;

	usbterm_try_open();
	if (!usbterm_ready)
		return;

	while (!gs_write((const unsigned char *)&c, 1)) {
		usbterm_pump();
		WATCHDOG_RESET();
		if (++guard > 100000)
			return;
	}
	usbterm_pump();
}

static void usbterm_puts(struct stdio_dev *dev, const char *s)
{
	int len = strlen(s);
	int guard = 0;

	usbterm_try_open();
	if (!usbterm_ready)
		return;

	while (len > 0) {
		int n = gs_write((const unsigned char *)s, len);

		if (n > 0) {
			s += n;
			len -= n;
			guard = 0;
		}
		usbterm_pump();
		WATCHDOG_RESET();
		if (++guard > 500000)
			break;
	}
}

static int usbterm_start(struct stdio_dev *dev)
{
	return 0;
}

static int usbterm_stop(struct stdio_dev *dev)
{
	return 0;
}

/*
 * Bring the panel up like fastboot_mode()/normal boot do: init the
 * framebuffer + display controller, flip it on and enable the backlight,
 * then draw the mode banner on the LCD.
 */
static void usbterm_lcd_init(void)
{
	drv_lcd_init();

	if (!lcd_is_enabled) {
		printf("[usbterm] LCD init failed\n");
		return;
	}

	lcd_enable();
	set_backlight(BACKLIGHT_ON);

	/* clear the boot menu text, start printing at the top of the panel */
	lcd_clear();
	lcd_position_cursor(0, 6);
}

static int usb_terminal_init(void)
{
	ulong start;

	usbterm_lcd_init();

	printf("[usbterm] initialising USB CDC-ACM gadget...\n");

	if (usb_driver_init(USB_SPEED_HIGH) < 0) {
		printf("[usbterm] usb_driver_init failed\n");
		return -1;
	}
	usbterm_usb_inited = 1;
	usbterm_pump();

	if (usb_serial_init() < 0) {
		printf("[usbterm] usb_serial_init failed\n");
		return -1;
	}

	start = get_timer(0);
	while (!usb_is_configured()) {
		usbterm_pump();
		WATCHDOG_RESET();
		if (get_timer(start) > 5000) {
			printf("[usbterm] enumeration timeout, will keep trying\n");
			break;
		}
		udelay(1000);
	}

	if (usb_is_configured()) {
		printf("[usbterm] USB enumerated, waiting for PC COM port...\n");
		start = get_timer(0);
		while (!usb_is_port_open()) {
			usbterm_pump();
			WATCHDOG_RESET();
			if (get_timer(start) > 15000) {
				printf("[usbterm] COM port not opened yet, continuing\n");
				break;
			}
			udelay(1000);
		}
	}

	memset(&usbterm_dev, 0, sizeof(usbterm_dev));
	strcpy(usbterm_dev.name, "usbterm");
	usbterm_dev.flags = DEV_FLAGS_INPUT | DEV_FLAGS_OUTPUT;
	usbterm_dev.start = usbterm_start;
	usbterm_dev.stop = usbterm_stop;
	usbterm_dev.putc = usbterm_putc;
	usbterm_dev.puts = usbterm_puts;
	usbterm_dev.tstc = usbterm_tstc;
	usbterm_dev.getc = usbterm_getc;

	if (stdio_register(&usbterm_dev) < 0) {
		printf("[usbterm] stdio_register failed\n");
		return -1;
	}

	usbterm_try_open();

	if (console_assign(stdin, "usbterm") < 0 ||
	    console_assign(stdout, "usbterm") < 0 ||
	    console_assign(stderr, "usbterm") < 0) {
		printf("[usbterm] console_assign failed\n");
		return -1;
	}

	printf("==================================================\n");
	printf(" U-Boot USB serial terminal (CDC-ACM / Type-C)\n");
	printf("   help           - list commands\n");
	printf("   cboot normal   - boot Android\n");
	printf("   usb_ether      - CDC-NCM network (tftpboot)\n");
	printf("==================================================\n\n");

	return 0;
}

static int do_usbterm(cmd_tbl_t *cmdtp, int flag, int argc, char *const argv[])
{
	extern void normal_mode(void);

	if (usb_terminal_init() < 0) {
		printf("[usbterm] init failed, falling back to normal boot\n");
		normal_mode();
		return 1;
	}

	return 0;
}

U_BOOT_CMD(
	usbterm, 1, 1, do_usbterm,
	"enter USB CDC-ACM serial terminal mode",
	"\n    - expose the U-Boot console on the Type-C port (CDC-ACM)"
);
