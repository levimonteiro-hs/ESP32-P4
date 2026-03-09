/*
 * Baropodômetro ESP32-P4 - Teste de Bandwidth USB CDC High Speed
 * Baseado no exemplo oficial Espressif:
 * https://github.com/espressif/esp-idf/tree/master/examples/peripherals/usb/device/tusb_serial_device
 */

#include <string.h>
#include <stdio.h>
#include "esp_log.h"
#include "esp_err.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "freertos/queue.h"
#include "tinyusb.h"
#include "tinyusb_default_config.h"
#include "tinyusb_cdc_acm.h"
#include "sdkconfig.h"
#include "esp_lv_adapter.h"
#include "lvgl.h"
#include "lvgl_adapter_init.h"

static const char *TAG = "baro";

#define FRAME_SIZE_MAX   12288
#define CMD_BUF_SIZE     256
#define RX_BUF_SIZE      CONFIG_TINYUSB_CDC_RX_BUFSIZE

// =============================================================================
// ESTADO
// =============================================================================

typedef struct {
    bool    aguardando;
    bool    coletando;
    bool    finalizado;
    int     frame_count;
    int     total_frames;
    float   freq_hz;
    float   throughput_kbs;
    int     frame_size;
} BarodState;

static BarodState g_state = { .aguardando = true };
static SemaphoreHandle_t g_state_mutex;

// =============================================================================
// USB CDC
// =============================================================================

static uint8_t rx_buf[RX_BUF_SIZE + 1];

typedef struct {
    uint8_t buf[RX_BUF_SIZE + 1];
    size_t  buf_len;
    uint8_t itf;
} app_message_t;

static QueueHandle_t app_queue;

void tinyusb_cdc_rx_callback(int itf, cdcacm_event_t *event)
{
    size_t rx_size = 0;
    esp_err_t ret = tinyusb_cdcacm_read(itf, rx_buf, RX_BUF_SIZE, &rx_size);
    if (ret == ESP_OK && rx_size > 0) {
        app_message_t msg = { .buf_len = rx_size, .itf = itf };
        memcpy(msg.buf, rx_buf, rx_size);
        // fromISR porque o callback pode ser chamado de contexto de interrupção
        BaseType_t woken = pdFALSE;
        xQueueSendFromISR(app_queue, &msg, &woken);
        portYIELD_FROM_ISR(woken);
    }
}

void tinyusb_cdc_line_state_changed_callback(int itf, cdcacm_event_t *event)
{
    int dtr = event->line_state_changed_data.dtr;
    int rts = event->line_state_changed_data.rts;
    ESP_LOGI(TAG, "Line state canal %d: DTR:%d RTS:%d", itf, dtr, rts);
}

// =============================================================================
// ENVIO CDC - sem vTaskDelay, flush com timeout fixo
// =============================================================================

static uint8_t g_fake_frame[FRAME_SIZE_MAX];

static void gerar_frame_ficticio(int size) {
    for (int i = 0; i < size; i++) g_fake_frame[i] = (uint8_t)(i & 0xFF);
}

static void cdc_write_all(int itf, const uint8_t *buf, size_t len)
{
    size_t sent = 0;
    while (sent < len) {
        size_t to_send = len - sent;
        
        // Escreve no buffer interno do TinyUSB
        size_t queued = tinyusb_cdcacm_write_queue(itf, buf + sent, to_send);
        
        if (queued > 0) {
            sent += queued;
            // Flush imediato com timeout curto para manter o fluxo High Speed
            tinyusb_cdcacm_write_flush(itf, pdMS_TO_TICKS(5));
        } else {
            // Buffer cheio: espera o Host (Windows) consumir
            tinyusb_cdcacm_write_flush(itf, pdMS_TO_TICKS(10));
            vTaskDelay(1); 
        }
    }

    // --- SEGURANÇA FINAL ---
    // Após enviar o frame completo, garante que o FIFO do hardware está vazio
    tinyusb_cdcacm_write_flush(itf, pdMS_TO_TICKS(10));
}

// =============================================================================
// UI LVGL
// =============================================================================

static lv_obj_t *lbl_status;
static lv_obj_t *lbl_frames;
static lv_obj_t *lbl_freq;
static lv_obj_t *lbl_throughput;
static lv_obj_t *bar_progress;

static void ui_update_timer_cb(lv_timer_t *timer) {
    if (xSemaphoreTake(g_state_mutex, 0) != pdTRUE) return;
    BarodState s = g_state;
    xSemaphoreGive(g_state_mutex);

    char buf[64];
    if (s.aguardando) {
        lv_label_set_text(lbl_status, "Aguardando Windows...");
        lv_obj_set_style_text_color(lbl_status, lv_palette_main(LV_PALETTE_AMBER), 0);
        lv_label_set_text(lbl_frames, "Frames: --/--");
        lv_label_set_text(lbl_freq, "Freq: -- Hz");
        lv_label_set_text(lbl_throughput, "Throughput: -- KB/s");
        lv_bar_set_value(bar_progress, 0, LV_ANIM_OFF);
    } else if (s.coletando) {
        lv_label_set_text(lbl_status, "Coletando...");
        lv_obj_set_style_text_color(lbl_status, lv_palette_main(LV_PALETTE_GREEN), 0);
        snprintf(buf, sizeof(buf), "Frames: %d/%d", s.frame_count, s.total_frames);
        lv_label_set_text(lbl_frames, buf);
        snprintf(buf, sizeof(buf), "Freq: %.1f Hz", s.freq_hz);
        lv_label_set_text(lbl_freq, buf);
        snprintf(buf, sizeof(buf), "Throughput: %.1f KB/s", s.throughput_kbs);
        lv_label_set_text(lbl_throughput, buf);
        int pct = (s.total_frames > 0) ? (s.frame_count * 100 / s.total_frames) : 0;
        lv_bar_set_value(bar_progress, pct, LV_ANIM_OFF);
    } else if (s.finalizado) {
        lv_label_set_text(lbl_status, "Concluido!");
        lv_obj_set_style_text_color(lbl_status, lv_palette_main(LV_PALETTE_BLUE), 0);
        snprintf(buf, sizeof(buf), "Frames: %d/%d", s.frame_count, s.total_frames);
        lv_label_set_text(lbl_frames, buf);
        snprintf(buf, sizeof(buf), "Freq final: %.1f Hz", s.freq_hz);
        lv_label_set_text(lbl_freq, buf);
        snprintf(buf, sizeof(buf), "Throughput: %.1f KB/s", s.throughput_kbs);
        lv_label_set_text(lbl_throughput, buf);
        lv_bar_set_value(bar_progress, 100, LV_ANIM_OFF);
    }
}

static void criar_ui(void) {
    lv_obj_t *scr = lv_screen_active();
    lv_obj_set_style_bg_color(scr, lv_color_make(20, 20, 30), 0);

    lv_obj_t *titulo = lv_label_create(scr);
    lv_label_set_text(titulo, "Baropodometro - Teste USB HS");
    lv_obj_set_style_text_color(titulo, lv_color_white(), 0);
    lv_obj_set_style_text_font(titulo, &lv_font_montserrat_24, 0);
    lv_obj_align(titulo, LV_ALIGN_TOP_MID, 0, 20);

    lbl_status = lv_label_create(scr);
    lv_label_set_text(lbl_status, "Aguardando Windows...");
    lv_obj_set_style_text_font(lbl_status, &lv_font_montserrat_24, 0);
    lv_obj_align(lbl_status, LV_ALIGN_CENTER, 0, -80);

    bar_progress = lv_bar_create(scr);
    lv_obj_set_size(bar_progress, 700, 30);
    lv_obj_align(bar_progress, LV_ALIGN_CENTER, 0, -20);
    lv_bar_set_range(bar_progress, 0, 100);

    lbl_frames = lv_label_create(scr);
    lv_obj_set_style_text_color(lbl_frames, lv_color_white(), 0);
    lv_obj_set_style_text_font(lbl_frames, &lv_font_montserrat_20, 0);
    lv_obj_align(lbl_frames, LV_ALIGN_CENTER, 0, 40);

    lbl_freq = lv_label_create(scr);
    lv_obj_set_style_text_color(lbl_freq, lv_color_white(), 0);
    lv_obj_set_style_text_font(lbl_freq, &lv_font_montserrat_20, 0);
    lv_obj_align(lbl_freq, LV_ALIGN_CENTER, 0, 80);

    lbl_throughput = lv_label_create(scr);
    lv_obj_set_style_text_color(lbl_throughput, lv_color_white(), 0);
    lv_obj_set_style_text_font(lbl_throughput, &lv_font_montserrat_20, 0);
    lv_obj_align(lbl_throughput, LV_ALIGN_CENTER, 0, 120);

    lv_timer_create(ui_update_timer_cb, 200, NULL);
}

// =============================================================================
// TASK DE COLETA
// =============================================================================

static void coleta_task(void *arg)
{
    app_message_t msg;
    uint8_t cmd_buf[CMD_BUF_SIZE];
    int cmd_idx = 0;
    memset(cmd_buf, 0, sizeof(cmd_buf));

    ESP_LOGI(TAG, "Aguardando USB montar...");
    while (!tud_mounted()) vTaskDelay(pdMS_TO_TICKS(100));
    ESP_LOGI(TAG, "USB CDC montado!");

    while (1) {
        while (!tud_mounted()) vTaskDelay(pdMS_TO_TICKS(100));

        // --- Recebe comando START do host ---
        cmd_idx = 0;
        memset(cmd_buf, 0, sizeof(cmd_buf));
        while (1) {
            if (xQueueReceive(app_queue, &msg, pdMS_TO_TICKS(100)) == pdTRUE) {
                for (size_t i = 0; i < msg.buf_len; i++) {
                    uint8_t c = msg.buf[i];
                    if (c == '\n' || c == '\r') {
                        if (cmd_idx > 0) goto cmd_pronto;
                    } else {
                        if (cmd_idx < CMD_BUF_SIZE - 1) cmd_buf[cmd_idx++] = c;
                    }
                }
            }
        }

cmd_pronto:;
        float rate_hz = 200.0f, duration = 5.0f;
        int baud = 0, frame_size = FRAME_SIZE_MAX;
        if (strncmp((char*)cmd_buf, "START", 5) == 0) {
            sscanf((char*)cmd_buf, "START|%f|%f|%d|%d",
                   &rate_hz, &duration, &baud, &frame_size);
        }

        if (frame_size > FRAME_SIZE_MAX) frame_size = FRAME_SIZE_MAX;
        int total_frames = (int)(rate_hz * duration);
        ESP_LOGI(TAG, "Config: %.0fHz | %.0fs | %d bytes | %d frames",
                 rate_hz, duration, frame_size, total_frames);

        gerar_frame_ficticio(frame_size);
        cdc_write_all(TINYUSB_CDC_ACM_0, (const uint8_t*)"READY", 5);

        xSemaphoreTake(g_state_mutex, portMAX_DELAY);
        g_state = (BarodState){
            .aguardando   = false,
            .coletando    = true,
            .total_frames = total_frames,
            .frame_size   = frame_size
        };
        xSemaphoreGive(g_state_mutex);

        // --- Loop de coleta ---
        // Estratégia: drena TODA a fila acumulada antes de processar,
        // para não perder triggers '$' que chegaram durante o envio do frame anterior.
        int64_t t_inicio = esp_timer_get_time();
        int frames_enviados = 0;
        int triggers_pendentes = 0;  // '$' recebidos mas ainda não processados

        while (frames_enviados < total_frames) {

            // 1. Drena fila: conta todos os '$' acumulados
            while (xQueueReceive(app_queue, &msg, 0) == pdTRUE) {
                for (size_t i = 0; i < msg.buf_len; i++) {
                    if (msg.buf[i] == '$') triggers_pendentes++;
                }
            }

            if (triggers_pendentes > 0) {
                // Processa UM frame por trigger pendente
                triggers_pendentes--;
                cdc_write_all(TINYUSB_CDC_ACM_0, g_fake_frame, frame_size);
                frames_enviados++;

                taskYIELD();
  

                // Atualiza display a cada 10 frames
                if (frames_enviados % 10 == 0) {
                    int64_t elapsed_us = esp_timer_get_time() - t_inicio;
                    float elapsed_s = elapsed_us / 1e6f;
                    xSemaphoreTake(g_state_mutex, portMAX_DELAY);
                    g_state.frame_count    = frames_enviados;
                    g_state.freq_hz        = frames_enviados / elapsed_s;
                    g_state.throughput_kbs = (frames_enviados * (float)frame_size / 1024.0f) / elapsed_s;
                    xSemaphoreGive(g_state_mutex);
                }
            } else {
                // Fila vazia — bloqueia aguardando próximo trigger
                // Timeout de 2× o período esperado para detectar travamento
                TickType_t timeout = pdMS_TO_TICKS((uint32_t)(2000.0f / rate_hz));
                if (timeout < 1) timeout = 1;
                if (xQueueReceive(app_queue, &msg, timeout) == pdTRUE) {
                    for (size_t i = 0; i < msg.buf_len; i++) {
                        if (msg.buf[i] == '$') triggers_pendentes++;
                    }
                }
                // Se timeout sem trigger: loop continua, não trava
            }
        }

        // --- FINALIZAÇÃO ---
        // Em vez de vTaskDelay(50), force o esvaziamento do hardware
        for(int i=0; i<5; i++) {
            tinyusb_cdcacm_write_flush(TINYUSB_CDC_ACM_0, pdMS_TO_TICKS(5));
        }

        const char* end_msg = "DONE\n";
        tinyusb_cdcacm_write_queue(TINYUSB_CDC_ACM_0, (const uint8_t*)end_msg, strlen(end_msg));
        tinyusb_cdcacm_write_flush(TINYUSB_CDC_ACM_0, pdMS_TO_TICKS(10));

        // Atualiza estado final
        int64_t elapsed_us = esp_timer_get_time() - t_inicio;
        float elapsed_s = elapsed_us / 1e6f;
        ESP_LOGI(TAG, "Concluido! %d frames em %.2fs | %.1f Hz | %.1f KB/s",
                 total_frames, elapsed_s,
                 total_frames / elapsed_s,
                 (total_frames * frame_size / 1024.0f) / elapsed_s);

        xSemaphoreTake(g_state_mutex, portMAX_DELAY);
        g_state.frame_count    = total_frames;
        g_state.freq_hz        = total_frames / elapsed_s;
        g_state.throughput_kbs = (total_frames * (float)frame_size / 1024.0f) / elapsed_s;
        g_state.coletando      = false;
        g_state.finalizado     = true;
        xSemaphoreGive(g_state_mutex);

        vTaskDelay(pdMS_TO_TICKS(3000));

        xSemaphoreTake(g_state_mutex, portMAX_DELAY);
        g_state.aguardando = true;
        g_state.finalizado = false;
        xSemaphoreGive(g_state_mutex);
    }
}

// =============================================================================
// APP MAIN
// =============================================================================

void app_main(void)
{
    g_state_mutex = xSemaphoreCreateMutex();
    // Fila maior (32 slots) para não perder triggers durante envio de frame
    app_queue = xQueueCreate(32, sizeof(app_message_t));
    assert(app_queue);

    ESP_LOGI(TAG, "Inicializando USB CDC High Speed...");
    const tinyusb_config_t tusb_cfg = TINYUSB_DEFAULT_CONFIG();
    ESP_ERROR_CHECK(tinyusb_driver_install(&tusb_cfg));

    tinyusb_config_cdcacm_t acm_cfg = {
        .cdc_port                     = TINYUSB_CDC_ACM_0,
        .callback_rx                  = &tinyusb_cdc_rx_callback,
        .callback_rx_wanted_char      = NULL,
        .callback_line_state_changed  = &tinyusb_cdc_line_state_changed_callback,
        .callback_line_coding_changed = NULL,
    };
    ESP_ERROR_CHECK(tinyusb_cdcacm_init(&acm_cfg));
    ESP_LOGI(TAG, "USB CDC HS pronto!");

    // Display via BSP
    bsp_display_cfg_t cfg = {
        .hw_cfg = {
            .hdmi_resolution = BSP_HDMI_RES_NONE,
            .dsi_bus = { .lane_bit_rate_mbps = BSP_LCD_MIPI_DSI_LANE_BITRATE_MBPS },
        },
    };
    lvgl_adapter_init(&cfg);
    bsp_display_backlight_on();

    esp_lv_adapter_lock(-1);
    criar_ui();
    esp_lv_adapter_unlock();

    // TinyUSB task roda na CPU1 (TINYUSB_DEFAULT_TASK_AFFINITY).
    // coleta_task vai para CPU0 para nao competir com ela.
    // LVGL tambem roda na CPU0 mas com prioridade menor (5).
    // Prioridade 10: acima do LVGL (5), abaixo do TinyUSB (5 no driver mas IRQ-driven).
    xTaskCreatePinnedToCore(coleta_task, "coleta", 8192, NULL, 10, NULL, 0);
}