/*
 * SPDX-FileCopyrightText: 2024 Pazzk <team@pazzk.net>
 *
 * SPDX-License-Identifier: MIT
 */

#include "qca/qca.h"

#include <errno.h>
#include <string.h>
#include <pthread.h>
#include <stdlib.h>

#include "libmcu/ringbuf.h"
#include "libmcu/spi.h"

#define QCA_RXQ_MAXSIZE		2048
#define QCA_SPI_WRAPPER_LEN	10
#define QCA_HW_BUFSIZE		3163 /* 0xC5B, the buffer in the device */
#define QCA_HW_PKT_LEN		4 /* added by hardware to each frame it holds */
#define QCA_ETH_HEADER_LEN	14
#define QCA_PACKET_MAXLEN	1518 /* 1500 payload + 14 header + 4 VLAN tag */

#define RX_PREFIX_LEN		12 /* hw-generated frame length + SOF + PL + Ver */
#define RX_POSTFIX_LEN		2 /* 0x5555 */

#if QCA_RX_MIN_PACKET_LEN < 14 || QCA_RX_MAX_PACKET_LEN > 1522 || \
		QCA_RX_MIN_PACKET_LEN > QCA_RX_MAX_PACKET_LEN
#error "QCA_RX_MIN_PACKET_LEN and QCA_RX_MAX_PACKET_LEN must be in 14 to 1522"
#endif

#if !defined(MIN)
#define MIN(a, b)		(((a) > (b))? (b) : (a))
#endif

#if !defined(MAX)
#define MAX(a, b)		(((a) > (b))? (a) : (b))
#endif

#if !defined(QCA_ERROR)
#define QCA_ERROR(...)
#endif

static struct {
	struct lm_spi_device *spi;
	struct ringbuf *rxq;
	pthread_mutex_t transaction_lock;
	qca_handler_t cb;
	void *cb_ctx;
	struct qca_rx_stats rx_stats;
} m;

static int writeread(struct lm_spi_device *iface, const void *tx, size_t txsize,
		void *rx, size_t rxsize)
{
	return lm_spi_writeread(iface, tx, txsize, rx, rxsize);
}

static uint16_t get_spi_frame_len(const void *frame, size_t frame_size)
{
	if (frame_size < 6) {
		return 0;
	}

	const uint8_t *p = (const uint8_t *)frame;
	return (uint16_t)((uint16_t)p[5] << 8) | p[4];
}

static bool validate_frame(const void *frame, size_t frame_size)
{
	const uint8_t *p = (const uint8_t *)frame;

	if (frame_size < QCA_SPI_WRAPPER_LEN || frame_size > QCA_MAX_BUFSIZE) {
		return false;
	}

	if ((p[0] != 0xaa) || ((p[0] ^ p[1] ^ p[2] ^ p[3]) != 0x00)) {
		return false;
	}

	uint16_t len = get_spi_frame_len(frame, frame_size);

	if (len > QCA_PACKET_MAXLEN ||
			frame_size < (size_t)(len + QCA_SPI_WRAPPER_LEN)) {
		return false;
	}

	if ((p[len + 8] != 0x55) || ((p[len + 8] ^ p[len + 9]) != 0x00)) {
		return false;
	}

	return true;
}

static size_t get_frame_size(const void *frame)
{
	uint16_t len = get_spi_frame_len(frame, 6);
	size_t frame_size = len + QCA_SPI_WRAPPER_LEN;

	if (!validate_frame(frame, frame_size)) {
		return 0;
	}

	return frame_size;
}

static uint8_t *encode_spi_frame(uint8_t *buf, size_t bufsize, size_t datasize)
{
	if (datasize > QCA_PACKET_MAXLEN ||
			bufsize < datasize + QCA_SPI_WRAPPER_LEN + 2) {
		QCA_ERROR("invalid parameters %u %u", datasize, bufsize);
		return NULL;
	}

        /* The first two bytes are placeholders for the command */
	buf[2] = 0xAA;
	buf[3] = 0xAA;
	buf[4] = 0xAA;
	buf[5] = 0xAA;
	buf[6] = (uint8_t)datasize; /* packet length */
	buf[7] = (uint8_t)(datasize >> 8);
	buf[8] = 0; /* protocol version */
	buf[9] = 0;
	/* ethernet frame */
	buf[10 + datasize] = 0x55;
	buf[11 + datasize] = 0x55;

	return &buf[10];
}

static void encode_spi_request(uint8_t *cmd, qca_reg_t reg, bool read_req,
		bool register_addr_mode)
{
	cmd[0] = (uint8_t)(reg >> 8);
	cmd[1] = (uint8_t)reg;

	if (read_req) {
		cmd[0] |= 0x80;
	}
	if (register_addr_mode) {
		cmd[0] |= 0x40;
	}
}

static int read_register(struct lm_spi_device *iface,
		qca_reg_t reg, uint16_t *value)
{
	uint8_t result[2];
	uint8_t cmd[2];
	encode_spi_request(cmd, reg, true, true);
	int err = writeread(iface, cmd, sizeof(cmd), result, sizeof(result));
	if (err == 0) {
		*value = (uint16_t)(((uint16_t)result[0] << 8) | result[1]);
	}
	return err;
}

static int write_register(struct lm_spi_device *iface,
		qca_reg_t reg, uint16_t value)
{
	uint8_t cmd[4];
	encode_spi_request(cmd, reg, false, true);
	cmd[3] = (uint8_t)(value & 0xff);
	cmd[2] = (uint8_t)(value >> 8);
	return writeread(iface, cmd, sizeof(cmd), 0, 0);
}

static int fetch_buffer(struct lm_spi_device *iface, uint16_t nr_to_write)
{
	uint8_t cmd[4];
	encode_spi_request(cmd, QCA_REG_BUFSIZE, false, true);
	cmd[2] = (uint8_t)(nr_to_write >> 8);
	cmd[3] = (uint8_t)(nr_to_write & 0xff);
	return writeread(iface, cmd, sizeof(cmd), 0, 0);
}

static int read_buffer(struct lm_spi_device *iface,
		void *buf, size_t expected_len)
{
	uint8_t cmd[2];
	encode_spi_request(cmd, QCA_REG_BUFFER, true, false);
	return writeread(iface, cmd, sizeof(cmd), buf, expected_len);
}

static int write_buffer(struct lm_spi_device *iface,
		void *data, size_t datasize)
{
	encode_spi_request((uint8_t *)data, QCA_REG_BUFFER, false, false);
	return writeread(iface, data, datasize + 2, 0, 0);
}

static int write_to_qca(void *data, size_t datasize)
{
	if (!data || datasize == 0 || datasize > QCA_MAX_BUFSIZE) {
		QCA_ERROR("invalid data %p %u", data, datasize);
		return -EINVAL;
	}

	int err;
	uint16_t wrbuf = 0;

	if ((err = read_register(m.spi, QCA_REG_WRBUF_AVAILABLE, &wrbuf)) ||
			wrbuf < datasize + QCA_HW_PKT_LEN) {
		QCA_ERROR("failed to write %u bytes: %d, %u",
				datasize, err, wrbuf);
		return -EIO;
	}

	if ((err = fetch_buffer(m.spi, (uint16_t)datasize)) == 0) {
		err = write_buffer(m.spi, data, datasize);
	}

	return err;
}

int qca_read_reg(qca_reg_t reg, uint16_t *value)
{
	int err;

	pthread_mutex_lock(&m.transaction_lock);
	err = read_register(m.spi, reg, value);
	pthread_mutex_unlock(&m.transaction_lock);

	return err;
}

int qca_write_reg(qca_reg_t reg, uint16_t value)
{
	int err;

	pthread_mutex_lock(&m.transaction_lock);
	err = write_register(m.spi, reg, value);
	pthread_mutex_unlock(&m.transaction_lock);

	return err;
}

int qca_clear_interrupt(void)
{
	return qca_write_reg(QCA_REG_INT_SRC, 0xffff);
}

int qca_read(void *buf, size_t bufsize)
{
	if (buf == NULL || bufsize == 0) {
		return -EINVAL;
	}

	pthread_mutex_lock(&m.transaction_lock);

	int err = -EIO;
	uint16_t available;

	if (read_register(m.spi, QCA_REG_RDBUF_AVAILABLE, &available) != 0) {
		goto out;
	}

	if (available == 0) {
		err = 0;
		goto out;
	}

	/* More than the device can hold. The line is likely to be floating. */
	if (available > QCA_HW_BUFSIZE + QCA_HW_PKT_LEN) {
		QCA_ERROR("invalid length %u", available);
		goto out;
	}

	const uint16_t len = (uint16_t)MIN((size_t)available, bufsize);

	if (fetch_buffer(m.spi, len) == 0) {
		if (read_buffer(m.spi, buf, len) == 0) {
			err = (int)len;
		}
	}

out:
	pthread_mutex_unlock(&m.transaction_lock);
	return err;
}

int qca_write_encoding(const void *data, size_t datasize)
{
	uint8_t buf[QCA_MAX_BUFSIZE];

	if (!data || datasize < QCA_ETH_HEADER_LEN) {
		return -EINVAL;
	}

	/* Short frames are to be padded by the host, as the receiver, Linux for
	 * one, drops what is below the minimum length of ethernet. */
	const size_t packet_len = MAX(datasize, QCA_MIN_PACKET_LEN);
	uint8_t *p = encode_spi_frame(buf, sizeof(buf), packet_len);

	if (!p) {
		return -EINVAL;
	}

	memcpy(p, data, datasize);
	memset(&p[datasize], 0, packet_len - datasize);

	pthread_mutex_lock(&m.transaction_lock);
	int err = write_to_qca(buf, get_frame_size(&buf[2]/*preserved cmd*/));
	pthread_mutex_unlock(&m.transaction_lock);

	return err;
}

static bool parse_rx_header(const uint8_t p[RX_PREFIX_LEN], size_t *packet_len)
{
	const uint32_t frame_len = ((uint32_t)p[0] << 24) |
		((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
	const size_t len = ((size_t)p[9] << 8) | p[8];

	if (p[10] != 0 || p[11] != 0) {
		return false;
	}
	if (p[4] != 0xaa || p[5] != 0xaa || p[6] != 0xaa || p[7] != 0xaa) {
		return false;
	}
	if (len < QCA_RX_MIN_PACKET_LEN) {
		QCA_ERROR("too short frame: %u", (unsigned int)len);
		m.rx_stats.too_short++;
		return false;
	}
	if (len > QCA_RX_MAX_PACKET_LEN) {
		QCA_ERROR("too long frame: %u", (unsigned int)len);
		m.rx_stats.too_long++;
		return false;
	}
	if (frame_len > QCA_MAX_BUFSIZE) {
		return false;
	}

	*packet_len = len;

	return true;
}

static void skip_byte(void)
{
	ringbuf_consume(m.rxq, 1);
	m.rx_stats.skipped_bytes++;
}

/* Delivers every complete frame in the queue. Returns -EAGAIN if the rest of
 * a frame is yet to come. Only one byte is dropped on a malformed frame, as a
 * valid one may begin within it. */
static int process_rxq(uint8_t *buf)
{
	while (ringbuf_length(m.rxq) > RX_PREFIX_LEN + RX_POSTFIX_LEN) {
		uint8_t prefix[RX_PREFIX_LEN];
		uint8_t postfix[RX_POSTFIX_LEN];
		size_t packet_len;

		ringbuf_peek(m.rxq, 0, prefix, sizeof(prefix));

		if (!parse_rx_header(prefix, &packet_len)) {
			skip_byte();
			continue;
		}

		const size_t total = RX_PREFIX_LEN + packet_len + RX_POSTFIX_LEN;

		if (ringbuf_length(m.rxq) < total) {
			return -EAGAIN;
		}

		ringbuf_peek(m.rxq, RX_PREFIX_LEN + packet_len,
				postfix, sizeof(postfix));

		if (postfix[0] != 0x55 || postfix[1] != 0x55) {
			m.rx_stats.bad_footer++;
			skip_byte();
			continue;
		}

		ringbuf_peek(m.rxq, RX_PREFIX_LEN, buf, packet_len);
		ringbuf_consume(m.rxq, total);

		if (m.cb) {
			(*m.cb)(buf, packet_len, m.cb_ctx);
		}
	}

	return 0;
}

int qca_input(const void *instream, size_t instream_len)
{
	const uint8_t *p = (const uint8_t *)instream;
	int err;

	if (p == NULL) {
		return -EINVAL;
	}
	if (m.rxq == NULL) { /* not initialized, or failed to */
		return -ENODEV;
	}

	uint8_t *buf = (uint8_t *)malloc(QCA_MAX_BUFSIZE);

	if (buf == NULL) {
		QCA_ERROR("failed to allocate buffer");
		return -ENOMEM;
	}

	/* The input may be larger than the space left in the queue. It always
	 * makes progress because what process_rxq() leaves behind is less than
	 * a frame, which is smaller than the queue. */
	do {
		const size_t written = ringbuf_write(m.rxq, p, instream_len);
		p += written;
		instream_len -= written;
		err = process_rxq(buf);
	} while (instream_len > 0);

	free(buf);

	return err;
}

void qca_get_rx_stats(struct qca_rx_stats *stats)
{
	*stats = m.rx_stats;
}

int qca_reset(void)
{
	return qca_write_reg(QCA_REG_SPI_CONFIG, 0x40);
}

/* Unit tests skip the device initialization unless they ask for it. */
#if !defined(UNIT_TEST) || defined(QCA_TEST_DEVICE_INIT)
static bool is_device_present(void)
{
	uint16_t signature = 0;

	/* The first read after reset may fail. Try once more. */
	for (int i = 0; i < 2; i++) {
		if (qca_read_reg(QCA_REG_SIGNATURE, &signature) == 0 &&
				signature == QCA_SIGNATURE) {
			return true;
		}
	}

	QCA_ERROR("QCA700x not found: %x", signature);

	return false;
}

static int initialize_device(void)
{
	uint16_t intsrc;
	int err;

	if (!is_device_present()) {
		return -ENODEV;
	}

	if ((err = qca_write_reg(QCA_REG_ACT_CTR, 2)) != 0 ||
			(err = qca_write_reg(QCA_REG_INT_ENABLE,
				0x41/*cpu_on and packet_available*/)) != 0) {
		return err;
	}

	/* Clear any interrupts that occurred before system initialization to
	 * avoid missing them. */
	if ((err = qca_read_reg(QCA_REG_INT_SRC, &intsrc)) != 0) {
		return err;
	}

	return qca_write_reg(QCA_REG_INT_SRC, intsrc);
}
#else
static int initialize_device(void)
{
	return 0;
}
#endif

int qca_init(struct lm_spi_device *spi_iface,
		qca_handler_t handler, void *handler_ctx)
{
	m.cb = handler;
	m.cb_ctx = handler_ctx;
	m.spi = spi_iface;
	m.rxq = ringbuf_create(QCA_RXQ_MAXSIZE);

	if (!m.rxq) {
		return -ENOMEM;
	}

	pthread_mutex_init(&m.transaction_lock, NULL);

	const int err = initialize_device();

	if (err) {
		qca_deinit();
		QCA_ERROR("QCA700x init failed(%d)", err);
	}

	return err;
}

void qca_deinit(void)
{
	if (!m.rxq) { /* not initialized, or failed to */
		return;
	}

	pthread_mutex_destroy(&m.transaction_lock);
	ringbuf_destroy(m.rxq);
	m.rxq = NULL;
}
