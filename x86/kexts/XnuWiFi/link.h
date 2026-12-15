/* SPDX-License-Identifier: GPL-2.0-only */
/* What XnuWiFi (the macOS kext) and xnu-wifi (the Linux program) say to each other on /dev/xnu-chan3. Every message is a
 * head and a body; lengths are multiples of 4 (the sender pads, ieLength tells the real one). */
#pragma once
#include <stdint.h>
#define XW_CHANNEL 3
#define XW_IES 2048
#define XW_MAX 4096
enum { XW_SCAN = 1, XW_HELLO,                   /* macOS asks; a hello is answered with XW_RADIO */
       XW_JOIN, XW_LEAVE,                       /* a join is answered with XW_JOINED or XW_FAILED */
       XW_FRAME = 32,                           /* both: one Ethernet frame, while joined */
       XW_RADIO = 64, XW_BEACON, XW_SCANNED,    /* Linux says */
       XW_JOINED, XW_FAILED, XW_LOST, XW_SIGNAL };
enum { XW_DFS = 1, XW_PASSIVE = 2 };
struct xw_head { uint32_t length; uint16_t type, zero; };       /* length: with the head */
struct xw_scan { uint8_t ssid[32], channels[32], ssidLength, restricted, zero[2]; };
struct xw_channel { uint8_t number, flags, zero[2]; };
struct xw_radio { char country[2]; uint16_t count; struct xw_channel channels[]; };
struct xw_beacon { uint8_t bssid[6], channel, zero; int32_t rssi; uint16_t interval, capability; uint32_t ieLength; uint8_t ies[]; };
/* own: the address macOS has now. number: the join's, which every answer about it carries. key: the PMK (WPA2-Personal) */
enum { XW_OPEN, XW_PSK };
struct xw_join { uint32_t number; uint8_t own[6], bssid[6], ssid[32], ssidLength, security, zero[2]; uint8_t key[32]; };
/* XW_JOINED: then comes the network's beacon, once. XW_FAILED: no link came. XW_LOST: the link is over. */
enum { XW_WHY_NONE, XW_WHY_KEY, XW_WHY_REFUSED, XW_WHY_TIMEOUT, XW_WHY_LINUX };
struct xw_link { uint32_t number; uint8_t bssid[6]; uint16_t reason; uint32_t why; };  /* reason: the access point's */
struct xw_signal { uint32_t number; int32_t rssi; uint32_t rate, beacons; };           /* Mbit/s; beacons since the join */
