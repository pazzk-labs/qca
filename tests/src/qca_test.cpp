#include "CppUTest/TestHarness.h"

#include <errno.h>
#include <string.h>

#include "qca/qca.h"
#include "libmcu/spi.h"

#define ARRAY_LEN(x)		(sizeof(x) / sizeof((x)[0]))
#define HEADER_LEN		12
#define OVERHEAD_LEN		14 /* header + footer */

static struct {
	uint8_t data[1600];
	size_t len;
} received[128];
static size_t nr_received;

static uint8_t stream[16384];
static size_t stream_len;

int lm_spi_writeread(struct lm_spi_device *dev,
		const void *txdata, size_t txdata_len,
		void *rxbuf, size_t rx_len) {
	(void)dev;
	(void)txdata;
	(void)txdata_len;
	if (rxbuf) {
		memset(rxbuf, 0, rx_len);
	}
	return 0;
}

static void on_frame(const void *frame, size_t frame_size, void *ctx) {
	(void)ctx;
	if (nr_received < ARRAY_LEN(received) &&
			frame_size <= sizeof(received[0].data)) {
		memcpy(received[nr_received].data, frame, frame_size);
		received[nr_received].len = frame_size;
	}
	nr_received++;
}

static uint8_t pattern(size_t index, uint8_t seed) {
	return (uint8_t)(seed + index % 31);
}

/* Appends a frame to the stream, and returns where it begins. */
static uint8_t *put_frame(size_t packet_len, uint8_t seed) {
	uint8_t *p = &stream[stream_len];
	const size_t hwlen = packet_len + 10;

	p[0] = p[1] = 0;
	p[2] = (uint8_t)(hwlen >> 8);
	p[3] = (uint8_t)hwlen;
	memset(&p[4], 0xaa, 4);
	p[8] = (uint8_t)packet_len;
	p[9] = (uint8_t)(packet_len >> 8);
	p[10] = p[11] = 0;
	for (size_t i = 0; i < packet_len; i++) {
		p[HEADER_LEN + i] = pattern(i, seed);
	}
	memset(&p[HEADER_LEN + packet_len], 0x55, 2);

	stream_len += packet_len + OVERHEAD_LEN;
	return p;
}

TEST_GROUP(QCA_INPUT) {
	void setup(void) {
		clear();
		LONGS_EQUAL(0, qca_init(NULL, on_frame, NULL));
	}
	void teardown(void) {
		qca_deinit();
	}

	void clear(void) {
		memset(received, 0, sizeof(received));
		nr_received = 0;
		stream_len = 0;
	}
	void check_received(size_t index, size_t packet_len, uint8_t seed) {
		CHECK(index < nr_received);
		LONGS_EQUAL(packet_len, received[index].len);
		for (size_t i = 0; i < packet_len; i++) {
			BYTES_EQUAL(pattern(i, seed), received[index].data[i]);
		}
	}
	/* Only the good frame following what is in the stream is delivered. */
	void check_recovery(void) {
		put_frame(60, 1);
		LONGS_EQUAL(0, qca_input(stream, stream_len));
		LONGS_EQUAL(1, nr_received);
		check_received(0, 60, 1);
	}
};

TEST(QCA_INPUT, ShouldDeliverFrame_WhenSingleFrameGiven) {
	put_frame(60, 1);
	LONGS_EQUAL(0, qca_input(stream, stream_len));
	LONGS_EQUAL(1, nr_received);
	check_received(0, 60, 1);
}

TEST(QCA_INPUT, ShouldReturnInval_WhenNullGiven) {
	LONGS_EQUAL(-EINVAL, qca_input(NULL, 1));
}

/* The leak detector of CppUTest fails this if a buffer is left unfreed. */
TEST(QCA_INPUT, ShouldReassemble_WhenFrameSplitAtAnyPosition) {
	put_frame(60, 1);

	for (size_t i = 1; i < stream_len; i++) {
		nr_received = 0;
		LONGS_EQUAL(i > OVERHEAD_LEN ? -EAGAIN : 0,
				qca_input(stream, i));
		LONGS_EQUAL(0, nr_received);
		LONGS_EQUAL(0, qca_input(&stream[i], stream_len - i));
		LONGS_EQUAL(1, nr_received);
		check_received(0, 60, 1);
	}
}

TEST(QCA_INPUT, ShouldReassemble_WhenGivenByteByByte) {
	for (uint8_t n = 0; n < 50; n++) { /* wraps the queue around */
		put_frame(100, n);
	}
	for (size_t i = 0; i < stream_len; i++) {
		qca_input(&stream[i], 1);
	}
	LONGS_EQUAL(50, nr_received);
	for (uint8_t n = 0; n < 50; n++) {
		check_received(n, 100, n);
	}
}

TEST(QCA_INPUT, ShouldDeliverAll_WhenBackToBackFramesGiven) {
	for (uint8_t n = 0; n < 4; n++) {
		put_frame(60, n);
	}
	LONGS_EQUAL(0, qca_input(stream, stream_len));
	LONGS_EQUAL(4, nr_received);
	for (uint8_t n = 0; n < 4; n++) {
		check_received(n, 60, n);
	}
}

TEST(QCA_INPUT, ShouldDeliverAll_WhenInputIsLargerThanQueue) {
	for (uint8_t n = 0; n < 100; n++) {
		put_frame(60, n);
	}
	LONGS_EQUAL(0, qca_input(stream, stream_len));
	LONGS_EQUAL(100, nr_received);
	for (uint8_t n = 0; n < 100; n++) {
		check_received(n, 60, n);
	}
}

TEST(QCA_INPUT, ShouldDeliverAll_WhenInputExceedsSpaceLeft) {
	put_frame(1518, 1);
	const size_t first = stream_len - 1;
	put_frame(1500, 2);

	LONGS_EQUAL(-EAGAIN, qca_input(stream, first));
	LONGS_EQUAL(0, qca_input(&stream[first], stream_len - first));
	LONGS_EQUAL(2, nr_received);
	check_received(0, 1518, 1);
	check_received(1, 1500, 2);
}

TEST(QCA_INPUT, ShouldDeliver_WhenPacketLengthIsOnBoundary) {
	const size_t len[] = { 60, 1500, 1514, 1518 };

	for (size_t i = 0; i < ARRAY_LEN(len); i++) {
		clear();
		put_frame(len[i], 1);
		LONGS_EQUAL(0, qca_input(stream, stream_len));
		LONGS_EQUAL(1, nr_received);
		check_received(0, len[i], 1);
	}
}

TEST(QCA_INPUT, ShouldDropAndRecover_WhenPacketLengthIsOutOfRange) {
	const size_t len[] = { 0, 1, QCA_RX_MIN_PACKET_LEN - 1,
		QCA_RX_MAX_PACKET_LEN + 1, 1532, 1533, 1600, 2034, 2035 };

	for (size_t i = 0; i < ARRAY_LEN(len); i++) {
		clear();
		uint8_t *p = put_frame(len[i], 1);
		p[2] = p[3] = 0; /* so that only the packet length is wrong */
		check_recovery();
	}
}

TEST(QCA_INPUT, ShouldRecover_WhenPacketLengthCanNeverBeReached) {
	uint8_t *p = put_frame(60, 1);
	p[8] = p[9] = 0xff;
	stream_len = HEADER_LEN;
	check_recovery();
}

TEST(QCA_INPUT, ShouldDropAndRecover_WhenSofIsInvalid) {
	uint8_t *p = put_frame(60, 1);
	p[6] = p[7] = 0; /* xor of all four is still zero */
	check_recovery();
}

TEST(QCA_INPUT, ShouldDropAndRecover_WhenFooterIsInvalid) {
	for (size_t i = 1; i <= 2; i++) {
		clear();
		put_frame(60, 1);
		stream[stream_len - i] = 0;
		check_recovery();
	}
}

TEST(QCA_INPUT, ShouldFindFrameInside_WhenFalseHeaderCoversIt) {
	uint8_t *p = put_frame(0, 0);
	p[8] = 100; /* covers the whole of the following frame */
	stream_len = HEADER_LEN;
	put_frame(60, 7);
	memset(&stream[stream_len], 0, 100);
	stream_len += 100;

	LONGS_EQUAL(0, qca_input(stream, stream_len));
	LONGS_EQUAL(1, nr_received);
	check_received(0, 60, 7);
}

TEST(QCA_INPUT, ShouldDropAndRecover_WhenHardwareLengthHasMsbSet) {
	uint8_t *p = put_frame(60, 1);
	p[0] = 0x80;
	check_recovery();
}

TEST(QCA_INPUT, ShouldCountDropped_WhenMalformedFramesGiven) {
	struct qca_rx_stats before, after;

	qca_get_rx_stats(&before);
	put_frame(QCA_RX_MIN_PACKET_LEN - 1, 1);
	put_frame(QCA_RX_MAX_PACKET_LEN + 1, 1);
	put_frame(1533, 1); /* hardware length is out of range as well */
	put_frame(60, 1);
	stream[stream_len - 1] = 0;
	const size_t dropped = stream_len;
	check_recovery();
	qca_get_rx_stats(&after);

	LONGS_EQUAL(1, after.too_short - before.too_short);
	LONGS_EQUAL(2, after.too_long - before.too_long);
	LONGS_EQUAL(1, after.bad_footer - before.bad_footer);
	LONGS_EQUAL(dropped, after.skipped_bytes - before.skipped_bytes);
}

TEST(QCA_INPUT, ShouldCountNothing_WhenValidFramesGiven) {
	struct qca_rx_stats before, after;

	qca_get_rx_stats(&before);
	put_frame(60, 1);
	put_frame(1518, 2);
	LONGS_EQUAL(0, qca_input(stream, stream_len));
	qca_get_rx_stats(&after);

	LONGS_EQUAL(2, nr_received);
	MEMCMP_EQUAL(&before, &after, sizeof(before));
}

TEST(QCA_INPUT, ShouldDeliver_WhenPacketLengthIsOnConfiguredLimit) {
	put_frame(QCA_RX_MIN_PACKET_LEN, 1);
	put_frame(QCA_RX_MAX_PACKET_LEN, 2);
	LONGS_EQUAL(0, qca_input(stream, stream_len));
	LONGS_EQUAL(2, nr_received);
	check_received(0, QCA_RX_MIN_PACKET_LEN, 1);
	check_received(1, QCA_RX_MAX_PACKET_LEN, 2);
}
