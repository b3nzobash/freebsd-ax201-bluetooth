/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Hands-Free Profile (HFP) Audio Gateway backend for virtual_oss.
 *
 * Device name: /dev/bluetooth/hfp-<bdaddr or name from /etc/bluetooth/hosts>
 *
 * Establishes an HFP service level connection over RFCOMM, opens a SCO
 * (CVSD, 8 kHz, 16-bit mono) link and exposes it as a full-duplex
 * (playback + microphone) device.  Audio is resampled between the
 * virtual_oss rate (an integer multiple of 8000 Hz) and 8000 Hz with a
 * polyphase FIR filter.  The output to the headset is clocked by the SCO
 * data received from it, so no drift is possible.
 *
 * Portions (RFCOMM SDP lookup) derived from rfcomm_sppd(1):
 * Copyright (c) 2003 Maksim Yevmenkin <m_evmenkin@yahoo.com>
 */

#include <sys/types.h>
#include <sys/socket.h>
#include <sys/soundcard.h>

#define L2CAP_SOCKET_CHECKED
#include <bluetooth.h>
#include <sdp.h>

#include <errno.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>
#include <unistd.h>

#include "backend.h"
#include "hfp.h"

#define	HFP_PREFIX	"/dev/bluetooth/hfp-"
#define	HFP_RATE	8000
#define	HFP_MAXFACT	24		/* up to 192 kHz */
#define	HFP_TAPS_PER	8		/* FIR taps per polyphase branch */
#define	HFP_TXQ		4096		/* samples @ 8 kHz */
#define	HFP_RXQ		(4096 * HFP_MAXFACT)
#define	HFP_SDP_SVC	0x111e		/* Handsfree */
#define	HFP_TIMEOUT	10000		/* ms, SLC setup */

/* AG supported features: none (=> CVSD only, no codec negotiation) */
#define	HFP_AG_FEATURES	0

struct hfp_state {
	int	refs;
	int	rfd;			/* RFCOMM control */
	int	sfd;			/* SCO audio */
	int	mtu;
	int	factor;
	volatile int stop;
	volatile int dead;
	pthread_t thr;
	int	thr_ok;
	bdaddr_t addr;
	char	name[64];

	/* AT parser */
	char	atbuf[512];
	int	atlen;
	int	slc;

	/* resampler */
	float	*h;			/* factor * HFP_TAPS_PER taps */
	int	ntaps;
	float	dhist[HFP_MAXFACT * HFP_TAPS_PER];	/* decimator history */
	int	dphase;
	float	ihist[HFP_TAPS_PER];	/* interpolator history */

	/* queues */
	int16_t	txq[HFP_TXQ];		/* 8 kHz mono towards headset */
	int	txlen;
	int16_t	*rxq;			/* hi-rate mono from headset */
	int	rxlen;

	int	block8;			/* samples @8k per virtual_oss block */
};

static struct hfp_state hfp;

static void
hfp_log(int pri, const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	vsyslog(pri, fmt, ap);
	va_end(ap);
}

/* ------------------------------------------------------------------ */
/* SDP: find RFCOMM channel of the Handsfree service                   */

static int
hfp_proto_list_parse(uint8_t const *start, uint8_t const *end, int *channel)
{
	int type, len, value;

	while (start < end) {
		if (end - start < 1)
			return (-1);
		SDP_GET8(type, start);
		switch (type) {
		case SDP_DATA_SEQ8:  SDP_GET8(len, start); break;
		case SDP_DATA_SEQ16: SDP_GET16(len, start); break;
		case SDP_DATA_SEQ32: SDP_GET32(len, start); break;
		default: return (-1);
		}
		if (end - start < 3)
			return (-1);
		SDP_GET8(type, start); len -= 1;
		if (type != SDP_DATA_UUID16)
			return (-1);
		SDP_GET16(value, start); len -= 2;
		if (value != SDP_UUID_PROTOCOL_RFCOMM) {
			start += len;
			continue;
		}
		if (end - start < 2)
			return (-1);
		SDP_GET8(type, start);
		if (type != SDP_DATA_UINT8)
			return (-1);
		SDP_GET8(*channel, start);
		return (0);
	}
	return (-1);
}

static int
hfp_channel_lookup(const bdaddr_t *remote, int *channel)
{
	uint8_t buffer[256];
	void *ss;
	uint16_t serv = HFP_SDP_SVC;
	uint32_t attr = SDP_ATTR_RANGE(SDP_ATTR_PROTOCOL_DESCRIPTOR_LIST,
	    SDP_ATTR_PROTOCOL_DESCRIPTOR_LIST);
	sdp_attr_t proto = { SDP_ATTR_INVALID, 0, sizeof(buffer), buffer };
	uint32_t type, len;
	uint8_t *p;

	if ((ss = sdp_open(NG_HCI_BDADDR_ANY, remote)) == NULL)
		return (-1);
	if (sdp_error(ss) != 0 ||
	    sdp_search(ss, 1, &serv, 1, &attr, 1, &proto) != 0 ||
	    proto.flags != SDP_ATTR_OK) {
		sdp_close(ss);
		return (-1);
	}
	sdp_close(ss);

	if (proto.vlen < 12)
		return (-1);
	p = proto.value;
	SDP_GET8(type, p);
	len = 0;
	if (type == SDP_DATA_ALT8) {
		SDP_GET8(len, p);
	} else if (type == SDP_DATA_ALT16) {
		SDP_GET16(len, p);
	} else if (type == SDP_DATA_ALT32) {
		SDP_GET32(len, p);
	}
	if (len > 0)
		SDP_GET8(type, p);
	switch (type) {
	case SDP_DATA_SEQ8:  SDP_GET8(len, p); break;
	case SDP_DATA_SEQ16: SDP_GET16(len, p); break;
	case SDP_DATA_SEQ32: SDP_GET32(len, p); break;
	default: return (-1);
	}
	return (hfp_proto_list_parse(p, buffer + proto.vlen, channel));
}

/* ------------------------------------------------------------------ */
/* AT command handling (we are the Audio Gateway)                      */

static void
hfp_send(const char *s)
{
	char buf[256];
	int n;

	n = snprintf(buf, sizeof(buf), "\r\n%s\r\n", s);
	if (write(hfp.rfd, buf, n) != n)
		hfp_log(LOG_WARNING, "hfp: rfcomm write failed: %m");
}

/* For bluezd, which shows it on the desktop */
static void
hfp_battery(int percent)
{
	char	path[64], tmp[72];
	FILE	*f;

	snprintf(path, sizeof(path), "/var/run/bt-battery.%s",
	    bt_ntoa(&hfp.addr, NULL));
	snprintf(tmp, sizeof(tmp), "%s.tmp", path);
	if ((f = fopen(tmp, "w")) == NULL)
		return;
	fprintf(f, "%d\n", percent);
	if (fclose(f) == 0)
		rename(tmp, path);
}

/* AT+IPHONEACCEV=<n>,<key>,<value>,...: key 1 is the battery, 0-9 */
static void
hfp_iphoneaccev(const char *p)
{
	int n, key, val, len;

	if (sscanf(p, "%d%n", &n, &len) != 1)
		return;
	for (p += len; n > 0 && sscanf(p, ",%d,%d%n", &key, &val, &len) == 2;
	    n--, p += len)
		if (key == 1 && val >= 0 && val <= 9)
			hfp_battery((val + 1) * 10);
}

static void
hfp_at_command(char *cmd)
{
	int percent;

	hfp_log(LOG_DEBUG, "hfp: HF -> %s", cmd);

	if (strncmp(cmd, "AT+BRSF=", 8) == 0) {
		char r[32];
		snprintf(r, sizeof(r), "+BRSF: %d", HFP_AG_FEATURES);
		hfp_send(r);
		hfp_send("OK");
	} else if (strcmp(cmd, "AT+CIND=?") == 0) {
		hfp_send("+CIND: (\"service\",(0,1)),(\"call\",(0,1)),"
		    "(\"callsetup\",(0-3)),(\"callheld\",(0-2)),"
		    "(\"signal\",(0-5)),(\"roam\",(0,1)),(\"battchg\",(0-5))");
		hfp_send("OK");
	} else if (strcmp(cmd, "AT+CIND?") == 0) {
		hfp_send("+CIND: 1,0,0,0,5,0,5");
		hfp_send("OK");
	} else if (strncmp(cmd, "AT+CMER=", 8) == 0) {
		hfp_send("OK");
		hfp.slc = 1;		/* no 3-way calling => SLC done */
	} else if (strcmp(cmd, "AT+CHLD=?") == 0) {
		hfp_send("+CHLD: (0,1,2,3)");
		hfp_send("OK");
	} else if (strcmp(cmd, "AT+COPS?") == 0) {
		hfp_send("+COPS: 0,0,\"FreeBSD\"");
		hfp_send("OK");
	} else if (strncmp(cmd, "AT+XAPL=", 8) == 0) {
		hfp_send("+XAPL=iPhone,2");	/* battery reports */
		hfp_send("OK");
	} else if (strncmp(cmd, "AT+IPHONEACCEV=", 15) == 0) {
		hfp_iphoneaccev(cmd + 15);
		hfp_send("OK");
	} else if (sscanf(cmd, "AT+BIEV=2,%d", &percent) == 1) {
		if (percent >= 0 && percent <= 100)
			hfp_battery(percent);
		hfp_send("OK");
	} else if (strncmp(cmd, "AT+VGS", 6) == 0 ||
	    strncmp(cmd, "AT+VGM", 6) == 0 ||
	    strncmp(cmd, "AT+CMEE", 7) == 0 ||
	    strncmp(cmd, "AT+CLIP", 7) == 0 ||
	    strncmp(cmd, "AT+CCWA", 7) == 0 ||
	    strncmp(cmd, "AT+NREC", 7) == 0 ||
	    strncmp(cmd, "AT+BIA", 6) == 0 ||
	    strncmp(cmd, "AT+BAC", 6) == 0 ||
	    strncmp(cmd, "AT+BCS", 6) == 0 ||
	    strncmp(cmd, "AT+BIND", 7) == 0 ||
	    strncmp(cmd, "AT+BIEV", 7) == 0 ||
	    strncmp(cmd, "AT+COPS=", 8) == 0 ||
	    strncmp(cmd, "AT+CNUM", 7) == 0 ||
	    strncmp(cmd, "AT+CLCC", 7) == 0 ||
	    strncmp(cmd, "AT+BTRH", 7) == 0 ||
	    strncmp(cmd, "AT+CKPD", 7) == 0 ||
	    strncmp(cmd, "AT+BVRA", 7) == 0 ||
	    strncmp(cmd, "AT+CHUP", 7) == 0 ||
	    strncmp(cmd, "AT+IPHONEACCEV", 14) == 0 ||
	    strncmp(cmd, "AT+APLSIRI", 10) == 0) {
		hfp_send("OK");
	} else {
		hfp_log(LOG_INFO, "hfp: unsupported AT command: %s", cmd);
		hfp_send("ERROR");
	}
}

/* Read from RFCOMM and process complete commands. Returns -1 on error. */
static int
hfp_at_poll(int timeout_ms)
{
	struct pollfd pfd = { .fd = hfp.rfd, .events = POLLIN };
	int n, i;

	n = poll(&pfd, 1, timeout_ms);
	if (n < 0)
		return (errno == EINTR ? 0 : -1);
	if (n == 0)
		return (0);
	n = read(hfp.rfd, hfp.atbuf + hfp.atlen,
	    sizeof(hfp.atbuf) - 1 - hfp.atlen);
	if (n <= 0)
		return (-1);
	hfp.atlen += n;

	for (;;) {
		for (i = 0; i != hfp.atlen; i++) {
			if (hfp.atbuf[i] == '\r' || hfp.atbuf[i] == '\n')
				break;
		}
		if (i == hfp.atlen)
			break;
		hfp.atbuf[i] = 0;
		if (i > 0)
			hfp_at_command(hfp.atbuf);
		memmove(hfp.atbuf, hfp.atbuf + i + 1, hfp.atlen - i - 1);
		hfp.atlen -= i + 1;
	}
	if (hfp.atlen == (int)sizeof(hfp.atbuf) - 1)
		hfp.atlen = 0;		/* garbage, drop */
	return (0);
}

static void *
hfp_ctl_thread(void *arg __unused)
{
	while (!hfp.stop) {
		if (hfp_at_poll(200) < 0) {
			hfp_log(LOG_NOTICE, "hfp: control connection lost");
			hfp.dead = 1;
			break;
		}
	}
	return (NULL);
}

/* ------------------------------------------------------------------ */
/* Resampler                                                            */

static int
hfp_filter_init(int factor)
{
	int n, i;
	double fc, x, w, sum;

	n = factor * HFP_TAPS_PER;
	free(hfp.h);
	hfp.h = calloc(n, sizeof(float));
	if (hfp.h == NULL)
		return (-1);
	hfp.ntaps = n;
	/* low-pass at ~3.6 kHz relative to the high rate */
	fc = 3600.0 / (HFP_RATE * factor);
	sum = 0;
	for (i = 0; i != n; i++) {
		x = i - (n - 1) / 2.0;
		w = 0.42 - 0.5 * cos(2 * M_PI * i / (n - 1)) +
		    0.08 * cos(4 * M_PI * i / (n - 1));	/* Blackman */
		hfp.h[i] = (x == 0) ? 2 * fc :
		    sin(2 * M_PI * fc * x) / (M_PI * x);
		hfp.h[i] *= w;
		sum += hfp.h[i];
	}
	for (i = 0; i != n; i++)
		hfp.h[i] /= sum;	/* unity DC gain */
	memset(hfp.dhist, 0, sizeof(hfp.dhist));
	memset(hfp.ihist, 0, sizeof(hfp.ihist));
	hfp.dphase = 0;
	return (0);
}

static inline int16_t
hfp_clip(float v)
{
	if (v > 32767.0f)
		return (32767);
	if (v < -32768.0f)
		return (-32768);
	return ((int16_t)lrintf(v));
}

/* One 8 kHz sample in -> factor high-rate samples out */
static void
hfp_interp(int16_t in, int16_t *out)
{
	int p, k, f = hfp.factor;
	float acc;

	memmove(hfp.ihist + 1, hfp.ihist,
	    (HFP_TAPS_PER - 1) * sizeof(float));
	hfp.ihist[0] = in;
	for (p = 0; p != f; p++) {
		acc = 0;
		for (k = 0; k != HFP_TAPS_PER; k++)
			acc += hfp.h[p + k * f] * hfp.ihist[k];
		out[p] = hfp_clip(acc * f);
	}
}

/* One high-rate sample in; returns 1 and sets *out every factor samples */
static int
hfp_decim(float in, int16_t *out)
{
	int k;
	float acc;

	memmove(hfp.dhist + 1, hfp.dhist, (hfp.ntaps - 1) * sizeof(float));
	hfp.dhist[0] = in;
	if (++hfp.dphase < hfp.factor)
		return (0);
	hfp.dphase = 0;
	acc = 0;
	for (k = 0; k != hfp.ntaps; k++)
		acc += hfp.h[k] * hfp.dhist[k];
	*out = hfp_clip(acc);
	return (1);
}

/* ------------------------------------------------------------------ */
/* Connection management                                                */

static void
hfp_disconnect(void)
{
	hfp.stop = 1;
	if (hfp.sfd >= 0) {
		close(hfp.sfd);
		hfp.sfd = -1;
	}
	if (hfp.thr_ok) {
		pthread_join(hfp.thr, NULL);
		hfp.thr_ok = 0;
	}
	if (hfp.rfd >= 0) {
		close(hfp.rfd);
		hfp.rfd = -1;
	}
	free(hfp.rxq);
	hfp.rxq = NULL;
	hfp.slc = 0;
}

static int
hfp_connect(const char *devname, int samplerate)
{
	struct sockaddr_rfcomm ra;
	struct sockaddr_sco sa;
	struct hostent *he;
	const char *name;
	socklen_t sl;
	int channel, error, t;

	name = devname + sizeof(HFP_PREFIX) - 1;
	if (!bt_aton(name, &hfp.addr)) {
		if ((he = bt_gethostbyname(name)) == NULL) {
			hfp_log(LOG_ERR, "hfp: unknown device '%s'", name);
			return (-1);
		}
		bdaddr_copy(&hfp.addr, (bdaddr_t *)he->h_addr);
	}
	if (samplerate % HFP_RATE || samplerate / HFP_RATE > HFP_MAXFACT) {
		hfp_log(LOG_ERR, "hfp: sample rate %d is not a multiple of "
		    "8000", samplerate);
		return (-1);
	}
	hfp.factor = samplerate / HFP_RATE;
	if (hfp_filter_init(hfp.factor) < 0)
		return (-1);

	hfp.rfd = hfp.sfd = -1;
	hfp.stop = hfp.dead = 0;
	hfp.atlen = hfp.slc = 0;
	hfp.txlen = hfp.rxlen = 0;
	hfp.rxq = malloc(HFP_RXQ * sizeof(int16_t));
	if (hfp.rxq == NULL)
		return (-1);

	/*
	 * Headsets drop the connection when the music stream is closed; until
	 * that is over the lookup fails.
	 */
	for (t = 0; (error = hfp_channel_lookup(&hfp.addr, &channel)) != 0 &&
	    t != 4; t++)
		usleep(250000);
	if (error != 0) {
		hfp_log(LOG_ERR, "hfp: %s has no Handsfree service", name);
		goto fail;
	}

	/* RFCOMM service level connection */
	hfp.rfd = socket(PF_BLUETOOTH, SOCK_STREAM, BLUETOOTH_PROTO_RFCOMM);
	if (hfp.rfd < 0)
		goto fail;
	memset(&ra, 0, sizeof(ra));
	ra.rfcomm_len = sizeof(ra);
	ra.rfcomm_family = AF_BLUETOOTH;
	bdaddr_copy(&ra.rfcomm_bdaddr, NG_HCI_BDADDR_ANY);
	if (bind(hfp.rfd, (struct sockaddr *)&ra, sizeof(ra)) < 0)
		goto fail;
	bdaddr_copy(&ra.rfcomm_bdaddr, &hfp.addr);
	ra.rfcomm_channel = channel;
	if (connect(hfp.rfd, (struct sockaddr *)&ra, sizeof(ra)) < 0) {
		hfp_log(LOG_ERR, "hfp: RFCOMM connect to %s ch %d: %m",
		    name, channel);
		goto fail;
	}
	hfp_log(LOG_NOTICE, "hfp: RFCOMM connected to %s channel %d",
	    name, channel);

	for (t = 0; !hfp.slc && t < HFP_TIMEOUT; t += 100) {
		if (hfp_at_poll(100) < 0) {
			hfp_log(LOG_ERR, "hfp: SLC setup failed");
			goto fail;
		}
	}
	if (!hfp.slc) {
		hfp_log(LOG_ERR, "hfp: SLC setup timed out");
		goto fail;
	}
	/* give the headset a moment to send its post-SLC commands */
	for (t = 0; t < 500; t += 100)
		if (hfp_at_poll(100) < 0)
			goto fail;
	if (pthread_create(&hfp.thr, NULL, hfp_ctl_thread, NULL) != 0)
		goto fail;
	hfp.thr_ok = 1;

	/* SCO audio link */
	hfp.sfd = socket(PF_BLUETOOTH, SOCK_SEQPACKET, BLUETOOTH_PROTO_SCO);
	if (hfp.sfd < 0)
		goto fail;
	memset(&sa, 0, sizeof(sa));
	sa.sco_len = sizeof(sa);
	sa.sco_family = AF_BLUETOOTH;
	bdaddr_copy(&sa.sco_bdaddr, NG_HCI_BDADDR_ANY);
	if (bind(hfp.sfd, (struct sockaddr *)&sa, sizeof(sa)) < 0)
		goto fail;
	bdaddr_copy(&sa.sco_bdaddr, &hfp.addr);
	if (connect(hfp.sfd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
		hfp_log(LOG_ERR, "hfp: SCO connect: %m");
		goto fail;
	}
	sl = sizeof(hfp.mtu);
	if (getsockopt(hfp.sfd, SOL_SCO, SO_SCO_MTU, &hfp.mtu, &sl) < 0 ||
	    hfp.mtu <= 0)
		hfp.mtu = 48;
	hfp_log(LOG_NOTICE, "hfp: SCO connected, mtu %d, rate %d (x%d)",
	    hfp.mtu, samplerate, hfp.factor);
	return (0);

fail:
	hfp_disconnect();
	return (-1);
}

/* ------------------------------------------------------------------ */
/* virtual_oss backend glue                                             */

struct hfp_saved {
	struct voss_backend *pbe;
	void (*close)(struct voss_backend *);
	int (*transfer)(struct voss_backend *, void *, int);
	void (*delay)(struct voss_backend *, int *);
	int chn;
	int opened;
};
static struct hfp_saved hfp_saved[2];	/* 0 = rec, 1 = play */

int
hfp_match(const char *devname)
{
	return (strncmp(devname, HFP_PREFIX, sizeof(HFP_PREFIX) - 1) == 0);
}

static struct hfp_saved *
hfp_slot(struct voss_backend *pbe)
{
	return (hfp_saved[0].pbe == pbe ? &hfp_saved[0] : &hfp_saved[1]);
}

static void
hfp_close(struct voss_backend *pbe)
{
	struct hfp_saved *s = hfp_slot(pbe);

	if (s->opened) {
		s->opened = 0;
		if (--hfp.refs == 0) {
			hfp_disconnect();
			hfp_log(LOG_NOTICE, "hfp: disconnected");
		}
	}
	/* restore A2DP methods */
	pbe->close = s->close;
	pbe->transfer = s->transfer;
	pbe->delay = s->delay;
}

/* Receive one SCO packet and answer it with the same amount of data. */
static int
hfp_sco_io(void)
{
	struct pollfd pfd = { .fd = hfp.sfd, .events = POLLIN };
	int16_t in[256], out[256];
	int n, ns, i;

	if (hfp.dead)
		return (-1);
	n = poll(&pfd, 1, 1000);
	if (n <= 0) {
		if (n == 0)
			hfp_log(LOG_NOTICE, "hfp: no SCO data from headset");
		return (n == 0 || errno != EINTR ? -1 : 0);
	}
	n = recv(hfp.sfd, in, sizeof(in), 0);
	if (n <= 0)
		return (-1);
	ns = n / 2;

	/* headset -> host */
	for (i = 0; i != ns; i++) {
		if (hfp.rxlen + hfp.factor > HFP_RXQ)
			hfp.rxlen = 0;	/* overflow, should not happen */
		hfp_interp((int16_t)le16toh(in[i]), hfp.rxq + hfp.rxlen);
		hfp.rxlen += hfp.factor;
	}

	/* host -> headset, paced by received data */
	for (i = 0; i != ns; i++)
		out[i] = htole16(i < hfp.txlen ? hfp.txq[i] : 0);
	if (hfp.txlen > ns) {
		memmove(hfp.txq, hfp.txq + ns, (hfp.txlen - ns) * 2);
		hfp.txlen -= ns;
	} else {
		hfp.txlen = 0;
	}
	for (i = 0; i < ns * 2; i += hfp.mtu) {
		int len = ns * 2 - i;
		if (len > hfp.mtu)
			len = hfp.mtu;
		if (send(hfp.sfd, (char *)out + i, len, 0) < 0 &&
		    errno != ENOBUFS && errno != EAGAIN)
			return (-1);
	}
	return (0);
}

static int
hfp_rec_transfer(struct voss_backend *pbe, void *ptr, int len)
{
	struct hfp_saved *s = hfp_slot(pbe);
	int16_t *dst = ptr;
	int frames = len / (2 * s->chn);
	int i, c;

	while (hfp.rxlen < frames) {
		if (hfp_sco_io() < 0)
			return (-1);
	}
	for (i = 0; i != frames; i++)
		for (c = 0; c != s->chn; c++)
			dst[i * s->chn + c] = hfp.rxq[i];
	memmove(hfp.rxq, hfp.rxq + frames, (hfp.rxlen - frames) * 2);
	hfp.rxlen -= frames;
	return (frames * 2 * s->chn);
}

static int
hfp_play_transfer(struct voss_backend *pbe, void *ptr, int len)
{
	struct hfp_saved *s = hfp_slot(pbe);
	const int16_t *src = ptr;
	int frames = len / (2 * s->chn);
	int i, c, lim;
	float acc;
	int16_t o;

	if (hfp.dead)
		return (-1);
	for (i = 0; i != frames; i++) {
		acc = 0;
		for (c = 0; c != s->chn; c++)
			acc += src[i * s->chn + c];
		if (!hfp_decim(acc / s->chn, &o))
			continue;
		if (hfp.txlen == HFP_TXQ) {
			memmove(hfp.txq, hfp.txq + 1, (HFP_TXQ - 1) * 2);
			hfp.txlen--;
		}
		hfp.txq[hfp.txlen++] = o;
	}
	/* bound latency to ~60 ms */
	lim = 480;
	if (hfp.txlen > lim) {
		memmove(hfp.txq, hfp.txq + (hfp.txlen - lim / 2),
		    (lim / 2) * 2);
		hfp.txlen = lim / 2;
	}
	return (frames * 2 * s->chn);
}

static void
hfp_delay(struct voss_backend *pbe __unused, int *pdelay)
{
	*pdelay = -1;
}

int
hfp_open(struct voss_backend *pbe, int play, const char *devname,
    int samplerate, int *pchannels, int *pformat)
{
	struct hfp_saved *s = &hfp_saved[play ? 1 : 0];

	s->pbe = pbe;
	if (!s->opened) {
		s->close = pbe->close;
		s->transfer = pbe->transfer;
		s->delay = pbe->delay;
	}
	pbe->close = hfp_close;
	pbe->transfer = play ? hfp_play_transfer : hfp_rec_transfer;
	pbe->delay = hfp_delay;

	if (!(*pformat & AFMT_S16_NE))
		return (-1);
	*pformat = AFMT_S16_NE;
	if (*pchannels < 1)
		return (-1);
	if (*pchannels > 2)
		*pchannels = 2;
	s->chn = *pchannels;

	if (hfp.refs == 0 && hfp_connect(devname, samplerate) < 0)
		return (-1);
	hfp.refs++;
	s->opened = 1;
	return (0);
}
