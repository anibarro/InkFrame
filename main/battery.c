#include "battery.h"
#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_log.h"

#define BATTERY_CHANNEL ADC_CHANNEL_3 /* GPIO 4 */
#define SAMPLES 8

static adc_oneshot_unit_handle_t unit;
static adc_cali_handle_t cali;

int battery_percent_of(int millivolts)
{
    /* A lithium cell at rest: empty near 3.3 V, full at 4.2 V, flatter in the middle. */
    static const struct { int mv, percent; } curve[] = {
        {3300, 0}, {3500, 8}, {3600, 18}, {3700, 38}, {3800, 55}, {3900, 70}, {4000, 82}, {4100, 92}, {4200, 100},
    };
    if (millivolts <= curve[0].mv) return 0;
    for (unsigned i = 1; i < sizeof(curve) / sizeof(curve[0]); ++i) {
        if (millivolts <= curve[i].mv)
            return curve[i - 1].percent + (curve[i].percent - curve[i - 1].percent) * (millivolts - curve[i - 1].mv) / (curve[i].mv - curve[i - 1].mv);
    }
    return 100;
}

int battery_millivolts(void)
{
    if (!unit) {
        const adc_oneshot_unit_init_cfg_t init = {.unit_id = ADC_UNIT_1};
        if (adc_oneshot_new_unit(&init, &unit)) { unit = NULL; return -1; }
        const adc_oneshot_chan_cfg_t channel = {.atten = ADC_ATTEN_DB_12, .bitwidth = ADC_BITWIDTH_12};
        if (adc_oneshot_config_channel(unit, BATTERY_CHANNEL, &channel)) return -1;
        const adc_cali_curve_fitting_config_t config = {.unit_id = ADC_UNIT_1, .atten = ADC_ATTEN_DB_12, .bitwidth = ADC_BITWIDTH_12};
        if (adc_cali_create_scheme_curve_fitting(&config, &cali)) cali = NULL;
    }
    int sum = 0, count = 0;
    for (int i = 0; i < SAMPLES; ++i) {
        int raw;
        if (adc_oneshot_read(unit, BATTERY_CHANNEL, &raw) == ESP_OK) { sum += raw; ++count; }
    }
    if (!count) return -1;
    int raw = sum / count, millivolts;
    if (cali) { if (adc_cali_raw_to_voltage(cali, raw, &millivolts)) return -1; }
    else millivolts = raw * 3100 / 4095; /* roughly 12 dB attenuation without a calibration */
    return millivolts * 2;
}

int battery_percent(void)
{
    const int millivolts = battery_millivolts();
    if (millivolts < 0) return -1;
    ESP_LOGI("battery", "BATTERY,mv,%d,percent,%d", millivolts, battery_percent_of(millivolts));
    return battery_percent_of(millivolts);
}
