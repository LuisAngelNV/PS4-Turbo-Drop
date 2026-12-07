#ifndef QRCODE_H
#define QRCODE_H

#include <stdint.h>

#define QR_V3_SIZE 29

/* Encodes up to 53 bytes (e.g. "http://192.168.1.50:8080") into a 29x29 QR matrix (1=dark, 0=light). */
int qr_encode_v3(const char *text, uint8_t modules[QR_V3_SIZE][QR_V3_SIZE]);

#endif /* QRCODE_H */
