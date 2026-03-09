#ifndef _TUSB_CONFIG_H_
#define _TUSB_CONFIG_H_

// Chip alvo
#define CFG_TUSB_MCU    OPT_MCU_ESP32P4

// Modo Device (não Host)
#define CFG_TUD_ENABLED 1

// Habilita CDC (porta serial virtual)
#define CFG_TUD_CDC     1
#define CFG_TUD_CDC_RX_BUFSIZE  (12288 + 64)
#define CFG_TUD_CDC_TX_BUFSIZE  (12288 + 64)

// Desabilita o que não precisamos
#define CFG_TUD_MSC     0
#define CFG_TUD_HID     0
#define CFG_TUD_MIDI    0
#define CFG_TUD_VENDOR  0

#endif