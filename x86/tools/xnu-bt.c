// SPDX-License-Identifier: GPL-2.0-only
/*
 * xnu-bt: HCI H4 bridge between macOS XnuBluetooth (/dev/xnu-chan1 -> /dev/cu.BLTH)
 * and Linux Bluetooth hci0 (via HCI_CHANNEL_USER), or an offline mock responder (-m).
 */
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

#define CHAN_DEV "/dev/xnu-chan1"

#ifndef BTPROTO_HCI
#define BTPROTO_HCI 1
#endif
#ifndef HCI_CHANNEL_USER
#define HCI_CHANNEL_USER 1
#endif
#ifndef HCIDEVUP
#define HCIDEVUP _IOW('H', 201, int)
#define HCIDEVDOWN _IOW('H', 202, int)
#endif

struct sockaddr_hci {
	uint16_t hci_family;
	uint16_t hci_dev;
	uint16_t hci_channel;
};

static volatile sig_atomic_t stop;
static int verbose;
static void on_sig(int s) { (void)s; stop = 1; }

static int write_all(int fd, const uint8_t *buf, size_t len)
{
	size_t off = 0;
	int tries = 0;

	while (off < len && !stop) {
		ssize_t w = write(fd, buf + off, len - off);
		if (w > 0) {
			off += (size_t)w;
			tries = 0;
			continue;
		}
		if (w < 0 && (errno == EAGAIN || errno == EINTR)) {
			if (++tries > 200)
				return -1;
			usleep(1000);
			continue;
		}
		return -1;
	}
	return off == len ? 0 : -1;
}

static void send_cmd_complete(int chan_fd, uint16_t opcode, const uint8_t *ret, size_t ret_len)
{
	uint8_t ev[260];

	if (ret_len > 251)
		ret_len = 251;
	ev[0] = 0x04;			/* HCI Event */
	ev[1] = 0x0E;			/* Command Complete */
	ev[2] = (uint8_t)(3 + ret_len);
	ev[3] = 0x01;			/* Num_HCI_Command_Packets */
	ev[4] = (uint8_t)(opcode & 0xFF);
	ev[5] = (uint8_t)(opcode >> 8);
	if (ret_len)
		memcpy(ev + 6, ret, ret_len);
	if (write_all(chan_fd, ev, 6 + ret_len) < 0) {
		fprintf(stderr, "xnu-bt: write_all failed for 0x%04x: %s\n", opcode, strerror(errno));
	} else if (verbose) {
		fprintf(stderr, "xnu-bt: sent evt for 0x%04x (%zu B)\n", opcode, 6 + ret_len);
		fflush(stderr);
	}
}

static void handle_mock_cmd(int chan_fd, uint16_t opcode, const uint8_t *params, size_t plen)
{
	(void)params;
	(void)plen;
	uint8_t ok = 0x00;

	switch (opcode) {
	case 0x1001: { /* Read_Local_Version_Information */
		uint8_t r[9] = {
			0x00,		/* status */
			0x0B,		/* HCI version 5.2 */
			0x00, 0x10,	/* HCI rev */
			0x0B,		/* LMP version 5.2 */
			0x0F, 0x00,	/* Manufacturer Broadcom (0x000F) */
			0x00, 0x10	/* LMP subversion */
		};
		send_cmd_complete(chan_fd, opcode, r, sizeof(r));
		break;
	}
	case 0x1002: { /* Read_Local_Supported_Commands */
		uint8_t r[65] = { 0x00 };
		memset(r + 1, 0xFF, 40);
		send_cmd_complete(chan_fd, opcode, r, sizeof(r));
		break;
	}
	case 0x1003: { /* Read_Local_Supported_Features */
		uint8_t r[9] = { 0x00, 0xFF, 0xFF, 0x8F, 0xFE, 0xDB, 0xFF, 0x7B, 0x87 };
		send_cmd_complete(chan_fd, opcode, r, sizeof(r));
		break;
	}
	case 0x1004: { /* Read_Local_Extended_Features */
		uint8_t page = plen ? params[0] : 0;
		uint8_t r[11] = { 0x00, page, 0x02 };
		if (page == 0) {
			uint8_t f[8] = { 0xFF, 0xFF, 0x8F, 0xFE, 0xDB, 0xFF, 0x7B, 0x87 };
			memcpy(r + 3, f, 8);
		}
		send_cmd_complete(chan_fd, opcode, r, sizeof(r));
		break;
	}
	case 0x1005: { /* Read_Buffer_Size */
		uint8_t r[8] = { 0x00, 0xFD, 0x03, 0x40, 0x08, 0x00, 0x04, 0x00 };
		send_cmd_complete(chan_fd, opcode, r, sizeof(r));
		break;
	}
	case 0x1009: { /* Read_BD_ADDR */
		uint8_t r[7] = { 0x00, 0x55, 0x44, 0x33, 0x22, 0x11, 0x00 };
		send_cmd_complete(chan_fd, opcode, r, sizeof(r));
		break;
	}
	case 0x2002: { /* LE_Read_Buffer_Size */
		uint8_t r[4] = { 0x00, 0xFB, 0x00, 0x08 };
		send_cmd_complete(chan_fd, opcode, r, sizeof(r));
		break;
	}
	case 0x2003: { /* LE_Read_Local_Supported_Features */
		uint8_t r[9] = { 0x00, 0xFF, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 };
		send_cmd_complete(chan_fd, opcode, r, sizeof(r));
		break;
	}
	case 0x2007: { /* LE_Read_Advertising_Channel_Tx_Power */
		uint8_t r[2] = { 0x00, 0x04 };
		send_cmd_complete(chan_fd, opcode, r, sizeof(r));
		break;
	}
	case 0x200F: { /* LE_Read_White_List_Size / Filter Accept List */
		uint8_t r[2] = { 0x00, 0x20 };
		send_cmd_complete(chan_fd, opcode, r, sizeof(r));
		break;
	}
	case 0x201C: { /* LE_Read_Supported_States */
		uint8_t r[9] = { 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0x3F, 0x00, 0x00, 0x00 };
		send_cmd_complete(chan_fd, opcode, r, sizeof(r));
		break;
	}
	case 0x202F: { /* LE_Read_Maximum_Data_Length */
		uint8_t r[9] = { 0x00, 0xFB, 0x00, 0x48, 0x08, 0xFB, 0x00, 0x48, 0x08 };
		send_cmd_complete(chan_fd, opcode, r, sizeof(r));
		break;
	}
	default:
		send_cmd_complete(chan_fd, opcode, &ok, 1);
		break;
	}
}

static size_t h4_pkt_len(const uint8_t *buf, size_t avail)
{
	if (avail < 1)
		return 0;
	switch (buf[0]) {
	case 0x01: /* Command */
		if (avail < 4) return 0;
		return 4u + buf[3];
	case 0x02: /* ACL Data */
		if (avail < 5) return 0;
		return 5u + (size_t)buf[3] + ((size_t)buf[4] << 8);
	case 0x03: /* SCO Data */
		if (avail < 4) return 0;
		return 4u + buf[3];
	case 0x04: /* Event */
		if (avail < 3) return 0;
		return 3u + buf[2];
	default:
		return (size_t)-1;
	}
}

static int open_hci_user(int dev_id)
{
	int ctl = socket(AF_BLUETOOTH, SOCK_RAW | SOCK_CLOEXEC, BTPROTO_HCI);
	int fd;
	struct sockaddr_hci a;

	if (ctl >= 0) {
		ioctl(ctl, HCIDEVDOWN, dev_id);
		close(ctl);
	}
	fd = socket(AF_BLUETOOTH, SOCK_RAW | SOCK_CLOEXEC | SOCK_NONBLOCK, BTPROTO_HCI);
	if (fd < 0)
		return -1;
	memset(&a, 0, sizeof(a));
	a.hci_family = AF_BLUETOOTH;
	a.hci_dev = (uint16_t)dev_id;
	a.hci_channel = HCI_CHANNEL_USER;
	if (bind(fd, (struct sockaddr *)&a, sizeof(a)) < 0) {
		int e = errno;
		close(fd);
		errno = e;
		return -1;
	}
	return fd;
}

static void bring_hci_up(int dev_id)
{
	int ctl = socket(AF_BLUETOOTH, SOCK_RAW | SOCK_CLOEXEC, BTPROTO_HCI);
	if (ctl >= 0) {
		ioctl(ctl, HCIDEVUP, dev_id);
		close(ctl);
	}
}

int main(int argc, char **argv)
{
	int dev_id = 0, mock = 0, opt;
	int chan_fd = -1, hci_fd = -1;
	uint8_t rx[8192], hci_rx[8192];
	size_t rx_fill = 0, hci_fill = 0;

	while ((opt = getopt(argc, argv, "d:mv")) != -1) {
		if (opt == 'd')
			dev_id = atoi(optarg);
		else if (opt == 'm')
			mock = 1;
		else if (opt == 'v')
			verbose = 1;
		else
			return 2;
	}

	signal(SIGINT, on_sig);
	signal(SIGTERM, on_sig);
	signal(SIGHUP, on_sig);

	for (int i = 0; i < 60 && !stop; i++) {
		chan_fd = open(CHAN_DEV, O_RDWR | O_NONBLOCK | O_CLOEXEC);
		if (chan_fd >= 0 || errno != ENOENT)
			break;
		usleep(250000);
	}
	if (chan_fd < 0) {
		perror("xnu-bt: open " CHAN_DEV);
		return 1;
	}

	if (!mock) {
		hci_fd = open_hci_user(dev_id);
		if (hci_fd < 0) {
			perror("xnu-bt: HCI_CHANNEL_USER");
			close(chan_fd);
			return 1;
		}
		fprintf(stderr, "xnu-bt: bridged %s <-> hci%d (HCI_CHANNEL_USER)\n", CHAN_DEV, dev_id);
	} else {
		fprintf(stderr, "xnu-bt: mock H4 responder on %s\n", CHAN_DEV);
	}

	while (!stop) {
		struct pollfd pfd[2];
		int nfds = 1;

		pfd[0] = (struct pollfd){ .fd = chan_fd, .events = POLLIN };
		if (hci_fd >= 0) {
			pfd[1] = (struct pollfd){ .fd = hci_fd, .events = POLLIN };
			nfds = 2;
		}
		int r = poll(pfd, (nfds_t)nfds, 100);
		if (r < 0) {
			if (errno == EINTR)
				continue;
			break;
		}

		if (pfd[0].revents & (POLLERR | POLLHUP | POLLNVAL))
			break;
		if (pfd[0].revents & POLLIN) {
			ssize_t n = 0;
			while (rx_fill < sizeof(rx) &&
			       (n = read(chan_fd, rx + rx_fill, sizeof(rx) - rx_fill)) > 0)
				rx_fill += (size_t)n;
			if (n < 0 && errno == ENODEV)
				break;

			size_t off = 0;
			while (off < rx_fill) {
				size_t plen = h4_pkt_len(rx + off, rx_fill - off);
				if (plen == (size_t)-1) {
					fprintf(stderr, "xnu-bt: resync dropped H4 byte 0x%02x\n", rx[off]);
					off++;
					continue;
				}
				if (plen == 0 || off + plen > rx_fill)
					break;

				const uint8_t *pkt = rx + off;
				if (pkt[0] == 0x01) {
					uint16_t op = (uint16_t)pkt[1] | ((uint16_t)pkt[2] << 8);
					uint16_t ogf = op >> 10;
					if (ogf == 0x3F) {
						/* Return status=0 + echoed sub-type / non-UHE payload for Broadcom VSCs */
						uint8_t rsp[32] = { 0x00 };
						size_t rlen = 16;
						if (op == 0xfc79) {
							/* ReadVerboseConfigVersionInfo: non-zero chip/build */
							uint8_t ver[8] = { 0x00, 0x01, 0x50, 0x43, 0x01, 0x00, 0x02, 0x00 };
							memcpy(rsp, ver, sizeof(ver));
							rlen = 16;
						} else if (op == 0xfcfe && pkt[3] >= 1) {
							rsp[1] = pkt[4]; /* ReadFWInfo echoes infoType */
							rsp[2] = 0x02;
							rsp[3] = 0x02;   /* 2 = active HCI firmware (not UHE) */
							rlen = 32;
						}
						if (verbose && op != 0xfc4c)
							fprintf(stderr, "xnu-bt: intercepted vendor cmd 0x%04x (%u B%s%02x)\n",
								op, pkt[3], pkt[3] ? " p0=0x" : "", pkt[3] ? pkt[4] : 0);
						send_cmd_complete(chan_fd, op, rsp, rlen);
					} else if (mock) {
						if (verbose)
							fprintf(stderr, "xnu-bt: mock cmd 0x%04x (%u B)\n", op, pkt[3]);
						handle_mock_cmd(chan_fd, op, pkt + 4, pkt[3]);
					} else if (hci_fd >= 0) {
						write_all(hci_fd, pkt, plen);
					}
				} else if (hci_fd >= 0) {
					write_all(hci_fd, pkt, plen);
				}
				off += plen;
			}
			if (off > 0) {
				if (rx_fill > off)
					memmove(rx, rx + off, rx_fill - off);
				rx_fill -= off;
			}
		}

		if (hci_fd >= 0 && (pfd[1].revents & POLLIN)) {
			ssize_t n;
			while (hci_fill < sizeof(hci_rx) &&
			       (n = read(hci_fd, hci_rx + hci_fill, sizeof(hci_rx) - hci_fill)) > 0)
				hci_fill += (size_t)n;
			size_t hoff = 0;
			while (hoff < hci_fill) {
				size_t plen = h4_pkt_len(hci_rx + hoff, hci_fill - hoff);
				if (plen == (size_t)-1) {
					write_all(chan_fd, hci_rx + hoff, 1);
					hoff++;
					continue;
				}
				if (plen == 0 || hoff + plen > hci_fill)
					break;
				uint8_t *pkt = hci_rx + hoff;
				/* Present Broadcom Manufacturer ID (0x000F) on 0x1001 for BCM_4350C2 profile */
				if (pkt[0] == 0x04 && pkt[1] == 0x0E && plen >= 15 &&
				    pkt[4] == 0x01 && pkt[5] == 0x10 && pkt[6] == 0x00) {
					pkt[11] = 0x0F;
					pkt[12] = 0x00;
				}
				write_all(chan_fd, pkt, plen);
				hoff += plen;
			}
			if (hoff > 0) {
				if (hci_fill > hoff)
					memmove(hci_rx, hci_rx + hoff, hci_fill - hoff);
				hci_fill -= hoff;
			}
		}
	}

	if (hci_fd >= 0) {
		close(hci_fd);
		bring_hci_up(dev_id);
	}
	close(chan_fd);
	return 0;
}
