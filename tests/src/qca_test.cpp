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

static struct {
	int fail_at; /* n-th transfer to fail, 1 for the first. 0 for none */
	int count;
	uint16_t signature;
	uint16_t available;
	size_t requested; /* length written to BUFSIZE register */
	size_t data_len; /* length read from the buffer */
	uint16_t space; /* WRBUF_AVAILABLE */
	uint8_t written[1600]; /* written to the buffer including command */
	size_t written_len;
} spi;

static void reset_spi(void) {
	memset(&spi, 0, sizeof(spi));
	spi.signature = QCA_SIGNATURE;
}

int lm_spi_writeread(struct lm_spi_device *dev,
		const void *txdata, size_t txdata_len,
		void *rxbuf, size_t rx_len) {
	(void)dev;
	const uint8_t *tx = (const uint8_t *)txdata;
	uint8_t *rx = (uint8_t *)rxbuf;
	const bool is_register = tx[0] & 0x40;
	const uint16_t reg = (uint16_t)(((tx[0] & 0x3f) << 8) | tx[1]);

	if (++spi.count == spi.fail_at) {
		return -EBUSY;
	}

	if (is_register && rx) {
		const uint16_t value = reg == QCA_REG_SIGNATURE ? spi.signature :
			reg == QCA_REG_RDBUF_AVAILABLE ? spi.available :
			reg == QCA_REG_WRBUF_AVAILABLE ? spi.space : 0;
		LONGS_EQUAL(2, rx_len);
		rx[0] = (uint8_t)(value >> 8);
		rx[1] = (uint8_t)value;
	} else if (is_register && reg == QCA_REG_BUFSIZE) {
		LONGS_EQUAL(4, txdata_len);
		spi.requested = (size_t)((tx[2] << 8) | tx[3]);
	} else if (rx) {
		spi.data_len = rx_len;
		memset(rx, 0x5a, rx_len);
	} else if (!is_register) {
		CHECK(txdata_len <= sizeof(spi.written));
		memcpy(spi.written, tx, txdata_len);
		spi.written_len = txdata_len;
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
		reset_spi();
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

TEST_GROUP(QCA_READ) {
	uint8_t buf[2000];

	void setup(void) {
		reset_spi();
		LONGS_EQUAL(0, qca_init(NULL, NULL, NULL));
		reset_spi();
	}
	void teardown(void) {
		qca_deinit();
	}
};

TEST(QCA_READ, ShouldReturnInval_WhenNoBufferGiven) {
	spi.available = 100;
	LONGS_EQUAL(-EINVAL, qca_read(buf, 0));
	LONGS_EQUAL(-EINVAL, qca_read(NULL, sizeof(buf)));
	LONGS_EQUAL(0, spi.count);
}

TEST(QCA_READ, ShouldReturnZero_WhenNoDataAvailable) {
	LONGS_EQUAL(0, qca_read(buf, sizeof(buf)));
	LONGS_EQUAL(1, spi.count);
}

TEST(QCA_READ, ShouldReadAvailable_WhenBufferIsLargeEnough) {
	spi.available = 100;
	LONGS_EQUAL(100, qca_read(buf, sizeof(buf)));
	LONGS_EQUAL(100, spi.requested);
	LONGS_EQUAL(100, spi.data_len);
}

TEST(QCA_READ, ShouldReadAsMuchAsBufferHolds_WhenMoreAvailable) {
	/* 1532 is what a frame of the maximum length takes */
	const size_t size[] = { 1, 2, 3, 128, 1532 };
	spi.available = 3000;
	for (size_t i = 0; i < ARRAY_LEN(size); i++) {
		memset(buf, 0, sizeof(buf));
		LONGS_EQUAL(size[i], qca_read(buf, size[i]));
		LONGS_EQUAL(size[i], spi.requested);
		LONGS_EQUAL(size[i], spi.data_len);
		BYTES_EQUAL(0, buf[size[i]]);
	}
}

TEST(QCA_READ, ShouldNotTruncateSize_WhenBufferIsLargerThan16Bits) {
	static uint8_t large[65536 + 2];
	spi.available = 100;
	for (size_t i = 65536; i <= sizeof(large); i++) {
		LONGS_EQUAL(100, qca_read(large, i));
	}
}

TEST(QCA_READ, ShouldReturnError_WhenAvailableIsMoreThanDeviceHolds) {
	spi.available = 3167;
	LONGS_EQUAL(1532, qca_read(buf, 1532));
	spi.available = 3168;
	LONGS_EQUAL(-EIO, qca_read(buf, 1532));
	spi.available = 0xffff; /* MISO stuck high */
	LONGS_EQUAL(-EIO, qca_read(buf, 1532));
}

TEST(QCA_READ, ShouldReturnError_WhenAnyTransferFails) {
	for (int i = 1; i <= 3; i++) {
		reset_spi();
		spi.available = 100;
		spi.fail_at = i;
		LONGS_EQUAL(-EIO, qca_read(buf, sizeof(buf)));
		LONGS_EQUAL(i, spi.count);
	}
	/* and the lock is released */
	LONGS_EQUAL(100, qca_read(buf, sizeof(buf)));
}

TEST_GROUP(QCA_INIT) {
	void setup(void) {
		reset_spi();
	}
	void teardown(void) {
		qca_deinit();
	}
};

TEST(QCA_INIT, ShouldSucceed_WhenFirstSignatureReadFails) {
	spi.fail_at = 1;
	LONGS_EQUAL(0, qca_init(NULL, NULL, NULL));
}

TEST(QCA_INIT, ShouldReturnNodev_WhenSignatureMismatches) {
	spi.signature = 0;
	LONGS_EQUAL(-ENODEV, qca_init(NULL, NULL, NULL));
	LONGS_EQUAL(2, spi.count);
}

TEST(QCA_INIT, ShouldReturnError_WhenAnyTransferFailsAfterDetection) {
	for (int i = 2; i <= 5; i++) {
		reset_spi();
		spi.fail_at = i;
		LONGS_EQUAL(-EBUSY, qca_init(NULL, NULL, NULL));
		LONGS_EQUAL(i, spi.count);
	}
}

TEST(QCA_INIT, ShouldBeSafeToDeinit_WhenInitFailedOrNeverCalled) {
	qca_deinit();
	spi.signature = 0;
	LONGS_EQUAL(-ENODEV, qca_init(NULL, NULL, NULL));
	qca_deinit();
	qca_deinit();
}

TEST(QCA_INIT, ShouldRefuseInput_WhenNotInitialized) {
	const uint8_t data[20] = { 0, };
	LONGS_EQUAL(-ENODEV, qca_input(data, sizeof(data)));
}

TEST(QCA_INIT, ShouldSucceed_WhenCalledAgainAfterFailure) {
	spi.signature = 0;
	LONGS_EQUAL(-ENODEV, qca_init(NULL, NULL, NULL));
	reset_spi();
	LONGS_EQUAL(0, qca_init(NULL, NULL, NULL));
}

TEST_GROUP(QCA_WRITE) {
	uint8_t data[1600];

	void setup(void) {
		reset_spi();
		LONGS_EQUAL(0, qca_init(NULL, NULL, NULL));
		reset_spi();
		spi.space = 3000;
		for (size_t i = 0; i < sizeof(data); i++) {
			data[i] = pattern(i, 1);
		}
	}
	void teardown(void) {
		qca_deinit();
	}
};

TEST(QCA_WRITE, ShouldWriteFrame_WhenLengthIsOnBoundary) {
	const size_t len[] = { 60, 1500, 1501, 1514, 1518 };

	for (size_t i = 0; i < ARRAY_LEN(len); i++) {
		const uint8_t header[] = { 0, 0, 0xaa, 0xaa, 0xaa, 0xaa,
			(uint8_t)len[i], (uint8_t)(len[i] >> 8), 0, 0 };
		const uint8_t footer[] = { 0x55, 0x55 };

		LONGS_EQUAL(0, qca_write_encoding(data, len[i]));
		LONGS_EQUAL(len[i] + 10, spi.requested);
		LONGS_EQUAL(len[i] + 12, spi.written_len);
		MEMCMP_EQUAL(header, spi.written, sizeof(header));
		MEMCMP_EQUAL(data, &spi.written[10], len[i]);
		MEMCMP_EQUAL(footer, &spi.written[10 + len[i]], sizeof(footer));
	}
}

TEST(QCA_WRITE, ShouldReturnInval_WhenFrameIsTooLongOrNull) {
	LONGS_EQUAL(-EINVAL, qca_write_encoding(data, 1519));
	LONGS_EQUAL(-EINVAL, qca_write_encoding(NULL, 60));
	LONGS_EQUAL(0, spi.count);
}

TEST(QCA_WRITE, ShouldReturnError_WhenSpaceIsNotEnough) {
	const size_t len[] = { 60, 1518 };

	for (size_t i = 0; i < ARRAY_LEN(len); i++) {
		/* 10 for the SPI frame and 4 for what hardware adds */
		spi.written_len = 0;
		spi.space = (uint16_t)(len[i] + 13);
		LONGS_EQUAL(-EIO, qca_write_encoding(data, len[i]));
		LONGS_EQUAL(0, spi.written_len);

		spi.space = (uint16_t)(len[i] + 14);
		LONGS_EQUAL(0, qca_write_encoding(data, len[i]));
		LONGS_EQUAL(len[i] + 12, spi.written_len);
	}
}

TEST(QCA_WRITE, ShouldPadWithZeros_WhenFrameIsShorterThanMinimum) {
	const size_t len[] = { 14, 42, 54, 59 };
	const uint8_t zeros[60] = { 0, };

	for (size_t i = 0; i < ARRAY_LEN(len); i++) {
		LONGS_EQUAL(0, qca_write_encoding(data, len[i]));
		LONGS_EQUAL(70, spi.requested);
		LONGS_EQUAL(72, spi.written_len);
		BYTES_EQUAL(60, spi.written[6]);
		BYTES_EQUAL(0, spi.written[7]);
		MEMCMP_EQUAL(data, &spi.written[10], len[i]);
		MEMCMP_EQUAL(zeros, &spi.written[10 + len[i]], 60 - len[i]);
		BYTES_EQUAL(0x55, spi.written[70]);
		BYTES_EQUAL(0x55, spi.written[71]);
	}
}

TEST(QCA_WRITE, ShouldReturnInval_WhenShorterThanEthernetHeader) {
	LONGS_EQUAL(-EINVAL, qca_write_encoding(data, 0));
	LONGS_EQUAL(-EINVAL, qca_write_encoding(data, 13));
	LONGS_EQUAL(0, spi.count);
}
