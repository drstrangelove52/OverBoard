#include "audio.h"

#include <math.h>
#include <string.h>

#include "driver/gpio.h"
#include "driver/i2s_std.h"
#include "esp_check.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "config.h"

static const char *TAG = "audio";

// Pins laut Elecrow-Handbuch (V1.2): I2S1, Verstaerker-Enable ist aktiv low
#define PIN_BCLK 22
#define PIN_WS   21
#define PIN_DOUT 23
#define PIN_AMP  30

#define SAMPLE_RATE      16000
#define DEFAULT_VOLUME   40      // Prozent; der Verstaerker ist leise, 100 = Vollaussteuerung
#define CHUNK_PAIRS      512

typedef struct { uint16_t hz; uint16_t ms; } step_t;   // hz = 0: Pause, ms = 0: Ende

static const step_t SND_INFO[]  = { {880, 110}, {1320, 170}, {0, 0} };
static const step_t SND_OK[]    = { {660, 110}, {880, 110}, {1100, 200}, {0, 0} };
static const step_t SND_WARN[]  = { {1000, 150}, {0, 100}, {1000, 150}, {0, 100}, {1000, 150}, {0, 0} };
static const step_t SND_ALARM[] = { {800, 200}, {1300, 200}, {800, 200}, {1300, 200}, {800, 200}, {1300, 200}, {0, 0} };

typedef struct { const step_t *steps; int volume; bool click; int style; } job_t;   // click: steps wird nicht verwendet, style = Klangart

static i2s_chan_handle_t s_tx;
static QueueHandle_t s_queue;
static int16_t s_buf[CHUNK_PAIRS * 2];

static esp_err_t audio_init_hw(void)
{
    const gpio_config_t amp = { .pin_bit_mask = 1ULL << PIN_AMP, .mode = GPIO_MODE_OUTPUT };
    ESP_RETURN_ON_ERROR(gpio_config(&amp), TAG, "amp gpio");
    gpio_set_level(PIN_AMP, 1);   // aus

    i2s_chan_config_t cc = { .id = I2S_NUM_1, .role = I2S_ROLE_MASTER, .dma_desc_num = 6, .dma_frame_num = 256,
                             .auto_clear = true };
    ESP_RETURN_ON_ERROR(i2s_new_channel(&cc, &s_tx, NULL), TAG, "i2s channel");
    i2s_std_config_t std = {
        .clk_cfg = { .sample_rate_hz = SAMPLE_RATE, .clk_src = I2S_CLK_SRC_DEFAULT, .mclk_multiple = I2S_MCLK_MULTIPLE_256 },
        .slot_cfg = { .data_bit_width = I2S_DATA_BIT_WIDTH_16BIT, .slot_bit_width = I2S_SLOT_BIT_WIDTH_AUTO,
                      .slot_mode = I2S_SLOT_MODE_STEREO, .slot_mask = I2S_STD_SLOT_BOTH,
                      .ws_width = I2S_DATA_BIT_WIDTH_16BIT, .ws_pol = false, .bit_shift = true,
                      .left_align = true, .big_endian = false, .bit_order_lsb = false },
        .gpio_cfg = { .mclk = I2S_GPIO_UNUSED, .bclk = PIN_BCLK, .ws = PIN_WS, .dout = PIN_DOUT, .din = I2S_GPIO_UNUSED },
    };
    ESP_RETURN_ON_ERROR(i2s_channel_init_std_mode(s_tx, &std), TAG, "i2s std");
    return i2s_channel_enable(s_tx);
}

static void flush(size_t pairs)
{
    size_t written = 0;
    i2s_channel_write(s_tx, s_buf, pairs * 2 * sizeof(int16_t), &written, portMAX_DELAY);
}

// Verstaerker bleibt nach einem Ton noch kurz an: so setzt der naechste Klick ohne Einschaltverzoegerung ein.
#define AMP_HOLD_MS 800
static bool s_amp_on;

static void amp_set(bool on)
{
    if (on == s_amp_on) return;
    gpio_set_level(PIN_AMP, on ? 0 : 1);
    s_amp_on = on;
    if (on) vTaskDelay(pdMS_TO_TICKS(30));   // Einschwingzeit des Verstaerkers
}

static void flush_zero(int chunks)
{
    memset(s_buf, 0, sizeof(s_buf));
    for (int i = 0; i < chunks; i++) flush(CHUNK_PAIRS);
}

static void play_steps(const step_t *steps, int volume)
{
    if (volume < 0) volume = ob_config()->sound_volume;
    if (volume > 100) volume = 100;
    if (volume == 0) return;
    const float amp = 32000.f * volume / 100.f;
    const int att = SAMPLE_RATE / 125;   // 8 ms Ein-/Ausblenden gegen Knacken

    amp_set(true);

    size_t fill = 0;
    float phase = 0;
    for (const step_t *s = steps; s->ms; s++) {
        int n = SAMPLE_RATE * s->ms / 1000;
        float inc = 2.f * (float)M_PI * s->hz / SAMPLE_RATE;
        for (int i = 0; i < n; i++) {
            float env = 1.f;
            if (i < att) env = (float)i / att;
            else if (n - i < att) env = (float)(n - i) / att;
            int16_t v = s->hz ? (int16_t)(sinf(phase) * amp * env) : 0;
            phase += inc;
            if (phase > 2.f * (float)M_PI) phase -= 2.f * (float)M_PI;
            s_buf[fill * 2] = v;
            s_buf[fill * 2 + 1] = v;
            if (++fill == CHUNK_PAIRS) { flush(fill); fill = 0; }
        }
    }
    if (fill) flush(fill);
    flush_zero(2);                       // Stille hinterher
}

// ---- Tastenklick in mehreren Klangarten --------------------------------------------------------
// Jede Klangart ist eine Summe abklingender Sinustoene und kurzer Rauschstoesse (alles in Fliesskomma, dann auf 16 Bit
// begrenzt). Die Abtastrate ist 16 kHz: Obertoene bleiben unter 8 kHz.
//   0 soft    weiches Ticken wie ein Fingertipp auf Holz (45 ms)
//   1 ibm     alte IBM-Tastatur (Federn): nur gefiltertes Rauschen, keine Toene (Toene klingen nach Piepen). Heller kurzer Knacks beim
//             Einknicken der Feder, nach 8 ms das dumpfe Aufsetzen der Taste, nach 46 ms leiser das Loslassen (70 ms)
//   2 glass   heller Tipp auf Glas mit weichem Ausklingen (110 ms)
//   3 pop     kurzer Ton, der nach oben gleitet, wie eine Blase (80 ms)
//   4 wood    dumpfer trockener Klack (50 ms)

typedef struct {
    uint32_t rng;
    float lp, hp_prev, phase;
    float l1, l2, m1, m2;                  // zwei zweistufige Tiefpaesse fuer Aufsetzen und Loslassen (ibm)
} synth_t;

static const uint8_t CLICK_MS[CLICK_STYLES] = { 45, 70, 110, 80, 50 };
static const float CLICK_GAIN[CLICK_STYLES] = { 0.75f, 0.90f, 0.80f, 0.90f, 0.85f };

static float rnd(synth_t *y)
{
    y->rng ^= y->rng << 13;
    y->rng ^= y->rng >> 17;
    y->rng ^= y->rng << 5;
    return ((float)(y->rng & 0xFFFF) / 32768.f) - 1.f;
}

static inline float partial(float t, float f, float a, float tau)
{
    return t < 0.f ? 0.f : a * sinf(2.f * (float)M_PI * f * t) * expf(-t / tau);
}

// hochpassgefiltertes Rauschen (heller Knacks) und tiefpassgefiltertes (dumpf)
static float noise_hp(synth_t *y)
{
    float n = rnd(y);
    float out = n - y->hp_prev;
    y->hp_prev = n;
    return out * 0.5f;
}

static float noise_lp(synth_t *y)
{
    y->lp += 0.15f * (rnd(y) - y->lp);
    return y->lp * 3.f;
}

static float click_value(int style, float t, synth_t *y)
{
    switch (style) {
    case 1: {                                                       // ibm
        const float a = 0.35f;                                      // Tiefpass-Koeffizient: Grenze bei etwa 900 Hz, zweistufig = steiler
        float v = noise_hp(y) * expf(-t / 0.0010f) * 0.114f;       // Knacks beim Einknicken der Feder (1 ms)
        float tt = t - 0.008f;                                      // das Aufsetzen der Taste folgt nach 8 ms
        if (tt >= 0.f) {
            y->l1 += a * (rnd(y) - y->l1);
            y->l2 += a * (y->l1 - y->l2);
            v += y->l2 * 2.6f * expf(-tt / 0.0045f);               // dumpfes Aufsetzen (Rauschen, kein Ton)
        }
        float t2 = t - 0.046f;                                      // Loslassen: leiser und kuerzer
        if (t2 >= 0.f) {
            y->m1 += a * (rnd(y) - y->m1);
            y->m2 += a * (y->m1 - y->m2);
            v += noise_hp(y) * expf(-t2 / 0.0008f) * 0.05f + y->m2 * 1.17f * expf(-t2 / 0.0035f);
        }
        return v;
    }
    case 2:                                                         // glass
        return partial(t, 1400.f, 0.8f, 0.020f) + partial(t, 2150.f, 0.5f, 0.013f) + partial(t, 3300.f, 0.3f, 0.008f) + partial(t, 5200.f, 0.12f, 0.004f);
    case 3: {                                                       // pop: Ton gleitet von 480 nach 1000 Hz
        float f = 480.f + 520.f * (1.f - expf(-t / 0.012f));
        y->phase += 2.f * (float)M_PI * f / SAMPLE_RATE;
        return sinf(y->phase) * expf(-t / 0.016f);
    }
    case 4:                                                         // wood
        return noise_lp(y) * expf(-t / 0.004f) * 0.9f + partial(t, 420.f, 0.7f, 0.009f) + partial(t, 760.f, 0.35f, 0.005f);
    default:                                                        // soft
        return partial(t, 900.f, 1.0f, 0.007f) + partial(t, 2300.f, 0.35f, 0.003f);
    }
}

static void play_click(int volume, int style)
{
    if (volume > 100) volume = 100;
    if (volume <= 0) return;
    if (style < 0 || style >= CLICK_STYLES) style = 0;
    const float amp = 32000.f * volume / 100.f * CLICK_GAIN[style];
    const int n = SAMPLE_RATE * CLICK_MS[style] / 1000;
    const int rise = SAMPLE_RATE / 1500;           // ca. 0,7 ms Anstieg
    static uint32_t seed = 0x9E3779B9u;
    seed = seed * 1664525u + 1013904223u;                // jeder Klick etwas anders, wie bei echten Tasten
    synth_t y = { .rng = seed | 1u };

    amp_set(true);
    // Der Puffer fasst nur CHUNK_PAIRS Paare (512): in Stuecken schreiben, nie ueber das Ende hinaus
    size_t fill = 0;
    for (int i = 0; i < n; i++) {
        float t = (float)i / SAMPLE_RATE;
        float env = (i < rise) ? 0.5f * (1.f - cosf((float)M_PI * i / rise)) : 1.f;
        float v = click_value(style, t, &y) * env;
        if (v > 1.f) v = 1.f;
        if (v < -1.f) v = -1.f;
        int16_t s16 = (int16_t)(v * amp);
        s_buf[fill * 2] = s16;
        s_buf[fill * 2 + 1] = s16;
        if (++fill == CHUNK_PAIRS) { flush(fill); fill = 0; }
    }
    if (fill) flush(fill);
    flush_zero(1);
}

static void audio_task(void *arg)
{
    job_t job;
    for (;;) {
        if (xQueueReceive(s_queue, &job, s_amp_on ? pdMS_TO_TICKS(AMP_HOLD_MS) : portMAX_DELAY) == pdTRUE) {
            if (job.click) play_click(job.volume, job.style);
            else play_steps(job.steps, job.volume);
        } else {
            amp_set(false);              // laenger nichts mehr zu spielen: Verstaerker aus
        }
    }
}

esp_err_t audio_init(void)
{
    ESP_RETURN_ON_ERROR(audio_init_hw(), TAG, "Hardware");
    s_queue = xQueueCreate(4, sizeof(job_t));
    ESP_RETURN_ON_FALSE(s_queue, ESP_ERR_NO_MEM, TAG, "queue");
    ESP_RETURN_ON_FALSE(xTaskCreate(audio_task, "audio", 6144, NULL, 5, NULL) == pdPASS, ESP_FAIL, TAG, "task");
    ESP_LOGI(TAG, "Audio bereit");
    return ESP_OK;
}

void audio_play(const char *sound, int volume)
{
    if (!s_queue || !sound) return;
    const step_t *steps = NULL;
    if (!strncmp(sound, "click", 5)) {                // "click" = Klangart aus der Konfiguration, "click_<name>" = zum Anhoeren
        int style = ob_config()->click_style;
        if (sound[5] == '_') {
            int idx = config_click_style_index(sound + 6);
            if (idx < 0) return;
            style = idx;
        } else if (sound[5] != 0) {
            return;
        }
        job_t job = { .click = true, .volume = volume < 0 ? ob_config()->click_volume : volume, .style = style };
        xQueueSend(s_queue, &job, 0);
        return;
    }
    if (!strcmp(sound, "info")) steps = SND_INFO;
    else if (!strcmp(sound, "ok")) steps = SND_OK;
    else if (!strcmp(sound, "warn")) steps = SND_WARN;
    else if (!strcmp(sound, "alarm")) steps = SND_ALARM;
    if (!steps) return;
    job_t job = { .steps = steps, .volume = volume, .click = false };
    if (xQueueSend(s_queue, &job, 0) != pdTRUE) ESP_LOGW(TAG, "Tonwarteschlange voll, '%s' verworfen", sound);
}

void audio_click(void)
{
    const ob_config_t *cfg = ob_config();
    if (!s_queue || !cfg->click || cfg->click_volume <= 0) return;
    job_t job = { .click = true, .volume = cfg->click_volume, .style = cfg->click_style };
    xQueueSend(s_queue, &job, 0);       // voll: Klick verwerfen statt warten
}
