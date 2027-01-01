/*
 * SPDX-FileCopyrightText: 2024 Pazzk <team@pazzk.net>
 *
 * SPDX-License-Identifier: MIT
 */

#ifndef QCA_H
#define QCA_H

#if defined(__cplusplus)
extern "C" {
#endif

#include <stdbool.h>
#include "mme.h"

#define QCA_MAX_BUFSIZE		1532U /* 1500 eth frame + 30 spi frame + 2 cmd */
#define QCA_MIN_PACKET_LEN	60U /* ethernet frame minimum length */
#define QCA_SIGNATURE		0xAA55

/* Frames out of this range are dropped on reception. Override these at build
 * time, within 14 to 1522, to receive others: a header-only frame at least and
 * a double VLAN tagged one at most. Check the length in the handler before
 * lowering the minimum. */
#if !defined(QCA_RX_MIN_PACKET_LEN)
#define QCA_RX_MIN_PACKET_LEN	60
#endif
#if !defined(QCA_RX_MAX_PACKET_LEN)
#define QCA_RX_MAX_PACKET_LEN	1518 /* 1500 payload + 14 header + 4 VLAN tag */
#endif

enum {
	QCA_REG_BUFFER		= 0x0000,
	QCA_REG_BUFSIZE		= 0x0100,
	QCA_REG_WRBUF_AVAILABLE	= 0x0200,
	QCA_REG_RDBUF_AVAILABLE	= 0x0300,
	QCA_REG_SPI_CONFIG	= 0x0400,
	QCA_REG_SPI_STATUS	= 0x0500,
	QCA_REG_INT_SRC		= 0x0C00,
	QCA_REG_INT_ENABLE	= 0x0D00,
	QCA_REG_RDBUF_WATERMARK	= 0x1200,
	QCA_REG_WRBUF_WATERMARK	= 0x1300,
	QCA_REG_SIGNATURE	= 0x1A00,
	QCA_REG_ACT_CTR		= 0x1B00,
};
typedef uint16_t qca_reg_t;

typedef void (*qca_handler_t)(const void *frame, size_t frame_size, void *ctx);

struct lm_spi_device;

/** Counts since boot. They wrap around. */
struct qca_rx_stats {
	uint32_t too_short; /*< frames below QCA_RX_MIN_PACKET_LEN */
	uint32_t too_long; /*< frames over QCA_RX_MAX_PACKET_LEN */
	uint32_t bad_footer; /*< frames not ending with the footer */
	uint32_t skipped_bytes; /*< bytes dropped to find the next frame */
};

/**
 * @brief Initializes the QCA device.
 *
 * This function initializes the QCA device with the specified SPI interface and
 * sets up the handler for processing received data.
 *
 * @param[in] spi_iface Pointer to the SPI device interface.
 * @param[in] handler Callback function to handle received data.
 * @param[in] handler_ctx Context to be passed to the handler callback.
 *
 * @return 0 on success, or a negative error code on failure.
 */
int qca_init(struct lm_spi_device *spi_iface,
		qca_handler_t handler, void *handler_ctx);

/**
 * @brief Deinitializes the QCA device.
 *
 * This function deinitializes the QCA device and releases any resources that
 * were allocated during initialization.
 */
void qca_deinit(void);

/**
 * @brief Resets the QCA device.
 *
 * This function performs a soft reset operation on the QCA device, bringing it
 * back to its initial state.
 *
 * @return 0 on success, or a negative error code on failure.
 */
int qca_reset(void);

/**
 * @brief Reads a register from the QCA device.
 *
 * This function reads the value of the specified register from the QCA device.
 *
 * @param[in] reg The register to read.
 * @param[out] value Pointer to a variable where the read value will be stored.
 *
 * @return 0 on success, or a negative error code on failure.
 */
int qca_read_reg(qca_reg_t reg, uint16_t *value);

/**
 * @brief Writes a value to a register on the QCA device.
 *
 * This function writes the specified value to the specified register on the QCA
 * device.
 *
 * @param[in] reg The register to write to.
 * @param[in] value The value to write to the register.
 *
 * @return 0 on success, or a negative error code on failure.
 */
int qca_write_reg(qca_reg_t reg, uint16_t value);

/**
 * @brief Clears any pending interrupts on the QCA device.
 *
 * This function clears any interrupts that have occurred on the QCA device.
 * It ensures that the interrupt status is reset and no pending interrupts
 * are left uncleared.
 *
 * @return 0 on success, or a negative error code on failure.
 */
int qca_clear_interrupt(void);

/**
 * @brief Reads data from the QCA device.
 *
 * This function reads data from the QCA device into the provided buffer.
 *
 * @param[out] buf Pointer to the buffer where the read data will be stored.
 * @param[in] bufsize Size of the buffer, in bytes.
 *
 * @return The number of bytes read on success, 0 if there is no data to read,
 *         -EINVAL if the buffer is NULL or its size is 0, or -EIO if the SPI
 *         transfer fails or the device reports more than it can hold.
 */
int qca_read(void *buf, size_t bufsize);

/**
 * @brief Processes SPI decapsulation and delivers the Ethernet frame to the
 * callback.
 *
 * This function takes the input stream from SPI, decapsulates it, and then
 * delivers the resulting Ethernet frame to the specified callback function.
 * The input may hold a part of a frame, or several frames.
 *
 * @param[in] instream Pointer to the input stream data.
 * @param[in] instream_len Length of the input stream data.
 *
 * @return 0 on success, -EAGAIN if the input is accepted but the last frame is
 *         incomplete, or another negative error code on failure. 0 is returned
 *         as well if what remains is too short, up to 14 bytes, to tell.
 *
 * @note Do not pass the same input again on -EAGAIN. Pass what comes next.
 * @note This function is not thread-safe, and must not be called from the
 *       callback. The frame is valid only until the callback returns.
 */
int qca_input(const void *instream, size_t instream_len);

/**
 * @brief Gets how much is dropped on reception.
 *
 * @param[out] stats Pointer to where the counts are stored.
 *
 * @note The bytes of a dropped frame are counted in skipped_bytes as well.
 */
void qca_get_rx_stats(struct qca_rx_stats *stats);

/**
 * @brief Writes encoded data to the QCA device.
 *
 * This function encodes the given data and writes it to the QCA device over the
 * SPI interface.
 *
 * @param[in] data Pointer to the Ethernet frame to be encoded and written.
 * @param[in] datasize Size of the frame in bytes including the Ethernet header,
 *            from 14 to 1518. A frame shorter than 60 is padded with zeros.
 *
 * @return 0 on success, or a negative error code on failure.
 */
int qca_write_encoding(const void *data, size_t datasize);

#if defined(__cplusplus)
}
#endif

#endif /* QCA_H */
