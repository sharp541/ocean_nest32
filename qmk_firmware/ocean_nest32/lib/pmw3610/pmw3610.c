// This code is based on https://github.com/inorichi/zmk-pmw3610-driver
#include "pmw3610.h"

#include "atomic_util.h"
#include "gpio.h"
#include "pointing_device_internal.h"
#include "progmem.h"
#include "string.h"
#include "timer.h"
#include "wait.h"

// 12-bit two's complement value to int16_t
// adapted from
// https://stackoverflow.com/questions/70802306/convert-a-12-bit-signed-number-in-c
#define TOINT16(val, bits) (((struct { int16_t value : bits; }){val}).value)
#define CONSTRAIN(amt, low, high) ((amt) < (low) ? (low) : ((amt) > (high) ? (high) : (amt)))

static uint16_t current_cpi    = PMW3610_CPI;
static bool     sw_smart_flag  = false;
static bool     is_initialized = false;

const pointing_device_driver_t pmw3610_pointing_device_driver = {
    .init       = pmw3610_init_wrapper,
    .get_report = pmw3610_get_report,
    .set_cpi    = pmw3610_set_cpi_wrapper,
    .get_cpi    = pmw3610_get_cpi_wrapper,
};

bool pmw3610_spi_start(uint8_t sensor) {
    // TODO: only one sensor is supported
    gpio_write_pin_high(sclk_pin);
    if (cs_pin != NO_PIN) {
        gpio_write_pin_low(cs_pin);
    }
    wait_us(PMW3610_T_NCS_SCLK);
    return true;
}

bool pmw3610_spi_stop(uint8_t sensor) {
    // TODO: only one sensor is supported
    if (cs_pin != NO_PIN) {
        gpio_write_pin_high(cs_pin);
    }
    return true;
}

static void pmw3610_spi_write_byte(uint8_t data) {
    ATOMIC_BLOCK_RESTORESTATE {
        for (int8_t i = 7; i >= 0; i--) {
            gpio_write_pin_low(sclk_pin);
            gpio_write_pin(sdio_pin, data & (1 << i));
            wait_us(PMW3610_T_CLK_HALF);
            gpio_write_pin_high(sclk_pin);
            wait_us(PMW3610_T_CLK_HALF);
        }
    }
}

static uint8_t pmw3610_spi_read_byte(void) {
    uint8_t data = 0;
    ATOMIC_BLOCK_RESTORESTATE {
        for (int8_t i = 7; i >= 0; i--) {
            gpio_write_pin_low(sclk_pin);
            wait_us(PMW3610_T_CLK_HALF);
            gpio_write_pin_high(sclk_pin);
            wait_us(PMW3610_T_CLK_HALF);
            data |= (uint8_t)gpio_read_pin(sdio_pin) << i;
        }
    }
    return data;
}

bool _pmw3610_write(uint8_t sensor, uint8_t reg_addr, uint8_t data) {
    reg_addr |= PMW3610_SPI_WRITE_BIT;
    if (!pmw3610_spi_start(sensor)) {
        return false;
    }
    gpio_set_pin_output(sdio_pin);
    pmw3610_spi_write_byte(reg_addr);
    pmw3610_spi_write_byte(data);
    wait_us(PMW3610_T_SCLK_NCS_WR);
    pmw3610_spi_stop(sensor);

    wait_us(PMW3610_T_SWX);
    return true;
}

bool pmw3610_write(uint8_t sensor, uint8_t reg_addr, uint8_t data) {
    if (!_pmw3610_write(sensor, PMW3610_REG_SPI_CLK_ON_REQ, PMW3610_SPI_CLOCK_CMD_ENABLE)) {
        return false;
    }
    if (!_pmw3610_write(sensor, reg_addr, data)) {
        return false;
    }
    if (!_pmw3610_write(sensor, PMW3610_REG_SPI_CLK_ON_REQ, PMW3610_SPI_CLOCK_CMD_DISABLE)) {
        return false;
    }
    return true;
}

uint8_t pmw3610_read(uint8_t sensor, uint8_t reg_addr) {
    reg_addr &= ~PMW3610_SPI_WRITE_BIT;
    if (!pmw3610_spi_start(sensor)) {
        return 0;
    }
    gpio_set_pin_output(sdio_pin);
    pmw3610_spi_write_byte(reg_addr);
    gpio_set_pin_input(sdio_pin);
    wait_us(PMW3610_T_SRAD);
    uint8_t data = pmw3610_spi_read_byte();
    wait_us(PMW3610_T_NCS_SCLK);
    pmw3610_spi_stop(sensor);

    wait_us(PMW3610_T_SRX);
    return data;
}

bool pmw3610_read_burst(uint8_t sensor, uint8_t reg_addr, uint8_t *data, size_t len) {
    if (data == NULL || len == 0) {
        return false;
    }
    reg_addr &= ~PMW3610_SPI_WRITE_BIT;
    if (!pmw3610_spi_start(sensor)) {
        return false;
    }
    gpio_set_pin_output(sdio_pin);
    pmw3610_spi_write_byte(reg_addr);
    gpio_set_pin_input(sdio_pin);
    wait_us(PMW3610_T_SRAD_MOTBR);

    data[0] = pmw3610_spi_read_byte();
    if (reg_addr == PMW3610_REG_BURST_READ && !(data[0] & PMW3610_MOTION_BIT)) {
        // No motion detected: terminate burst early
        wait_us(PMW3610_T_NCS_SCLK);
        pmw3610_spi_stop(sensor);
        wait_us(PMW3610_T_BEXIT);
        return true;
    }

    for (size_t i = 1; i < len; i++) {
        data[i] = pmw3610_spi_read_byte();
    }

    wait_us(PMW3610_T_NCS_SCLK);
    pmw3610_spi_stop(sensor);
    wait_us(PMW3610_T_BEXIT);
    return true;
}

bool set_downshift_time(uint8_t sensor, uint8_t reg_addr, uint32_t time) {
    uint32_t maxtime;
    uint32_t mintime;

    switch (reg_addr) {
        case PMW3610_REG_RUN_DOWNSHIFT:
            /*
             * Run downshift time = PMW3610_REG_RUN_DOWNSHIFT
             *                      * 8 * pos-rate (fixed to 4ms)
             */
            maxtime = 32 * 255;
            mintime = 32; // hard-coded in pmw3610_async_init_configure
            break;

        case PMW3610_REG_REST1_DOWNSHIFT:
            /*
             * Rest1 downshift time = PMW3610_REG_REST1_DOWNSHIFT
             *                        * 16 * Rest1_sample_period (default 40 ms)
             */
            maxtime = 255 * 16 * PMW3610_REST1_SAMPLE_TIME_MS;
            mintime = 16 * PMW3610_REST1_SAMPLE_TIME_MS;
            break;

        case PMW3610_REG_REST2_DOWNSHIFT:
            /*
             * Rest2 downshift time = PMW3610_REG_REST2_DOWNSHIFT
             *                        * 128 * Rest2 rate (default 100 ms)
             */
            maxtime = 255 * 128 * PMW3610_REST2_SAMPLE_TIME_MS;
            mintime = 128 * PMW3610_REST2_SAMPLE_TIME_MS;
            break;
        default:
            pd_dprintf("PMW3610 (%d): set_downshift_time: not supported addr %d\n", sensor, reg_addr);
            return false;
    }

    if ((time > maxtime) || (time < mintime)) {
        pd_dprintf("PMW3610 (%d): set_downshift_time: out of range %lu\n", sensor, time);
        return false;
    }

    /* Convert time to register value */
    uint8_t value = time / mintime;

    if (!pmw3610_write(sensor, reg_addr, value)) {
        pd_dprintf("PMW3610 (%d): set_downshift_time: failed to write %d\n", sensor, value);
        return false;
    }
    return true;
}

bool set_sample_time(uint8_t sensor, uint8_t reg_addr, uint32_t sample_time) {
    uint32_t maxtime = 2550;
    uint32_t mintime = 10;
    if ((sample_time > maxtime) || (sample_time < mintime)) {
        pd_dprintf("PMW3610 (%d): set_sample_time: out of range %lu\n", sensor, sample_time);
        return false;
    }

    uint8_t value = sample_time / mintime;

    /* The sample time is (reg_value * mintime ) ms. 0x00 is rounded to 0x1 */
    if (!pmw3610_write(sensor, reg_addr, value)) {
        pd_dprintf("PMW3610 (%d): set_sample_time: failed to write %d\n", sensor, value);
        return false;
    }
    return true;
}

void pmw3610_set_cpi(uint8_t sensor, uint16_t cpi) {
    /* Set resolution with CPI step of 200 cpi
     * 0x1: 200 cpi (minimum cpi)
     * 0x2: 400 cpi
     * 0x3: 600 cpi
     * :
     */

    if ((cpi > PMW3610_MAX_CPI) || (cpi < PMW3610_MIN_CPI)) {
        pd_dprintf("PMW3610 (%d): set_cpi: out of range %u\n", sensor, cpi);
        return;
    }

    // Convert CPI to register value
    uint8_t value = (cpi / PMW3610_CPI_STEP);

    /* set the cpi */
    pmw3610_write(sensor, PMW3610_REG_SPI_PAGE0, 0xFF);
    pmw3610_write(sensor, PMW3610_REG_RES_STEP, value);
    pmw3610_write(sensor, PMW3610_REG_SPI_PAGE1, 0x00);
    current_cpi = (uint16_t)value * PMW3610_CPI_STEP;
}

bool pmw3610_init(uint8_t sensor) {
#ifdef motion_pin
    if (motion_pin != NO_PIN) {
        gpio_set_pin_input(motion_pin);
    }
#endif
#ifdef SPI_MISO_PIN
    // Keep unused MISO pin Hi-Z (no pull-up) when 3-wire SDIO shares the sensor board line
    if (SPI_MISO_PIN != sdio_pin) {
        gpio_set_pin_input(SPI_MISO_PIN);
    }
#endif
    // SPI Mode 3 idle state: SCLK high, NCS high
    gpio_set_pin_output(sclk_pin);
    gpio_write_pin_high(sclk_pin);
    gpio_set_pin_output(sdio_pin);
    gpio_write_pin_high(sdio_pin);
    if (cs_pin != NO_PIN) {
        gpio_set_pin_output(cs_pin);
        gpio_write_pin_high(cs_pin);
    }

    is_initialized = false;
    sw_smart_flag  = false;

    // Wait for power rail stabilization (especially when powered via TRRS as slave)
    wait_ms(50);

    bool sensor_ready = false;
    for (uint8_t attempt = 0; attempt < 3; attempt++) {
        if (!pmw3610_write(sensor, PMW3610_REG_POWER_UP_RESET, PMW3610_POWERUP_CMD_RESET)) {
            wait_ms(50);
            continue;
        }
        wait_ms(200);
        if (!pmw3610_write(sensor, PMW3610_REG_OBSERVATION, 0x00)) {
            wait_ms(50);
            continue;
        }
        wait_ms(100);
        uint8_t obs = pmw3610_read(sensor, PMW3610_REG_OBSERVATION);
        if ((obs & 0x0F) != 0x0F) {
            pd_dprintf("PMW3610 (%d): unexpected observation: %d\n", sensor, obs);
            wait_ms(50);
            continue;
        }
        uint8_t product_id = pmw3610_read(sensor, PMW3610_REG_PROD_ID);
        if (product_id != PMW3610_PRODUCT_ID) {
            pd_dprintf("PMW3610 (%d): unexpected product id: %d\n", sensor, product_id);
            wait_ms(50);
            continue;
        }
        sensor_ready = true;
        break;
    }

    if (!sensor_ready) {
        return false;
    }

    pmw3610_read(sensor, PMW3610_REG_MOTION);
    pmw3610_read(sensor, PMW3610_REG_DELTA_X_L);
    pmw3610_read(sensor, PMW3610_REG_DELTA_Y_L);
    pmw3610_read(sensor, PMW3610_REG_DELTA_XY_H);

    pmw3610_set_cpi(sensor, PMW3610_CPI);
    pmw3610_write(sensor, PMW3610_REG_PERFORMANCE, PMW3610_PERFORMANCE_VALUE);
    set_downshift_time(sensor, PMW3610_REG_RUN_DOWNSHIFT, 128);
    set_sample_time(sensor, PMW3610_REG_REST1_PERIOD, PMW3610_REST1_SAMPLE_TIME_MS);
    set_downshift_time(sensor, PMW3610_REG_REST1_DOWNSHIFT, 9600);
    is_initialized = true;
    return true;
}

uint16_t pmw3610_get_cpi(uint8_t sensor) {
    // Return cached CPI instead of switching SPI pages on every split poll
    (void)sensor;
    return current_cpi;
}

bool pmw3610_init_wrapper(void) {
    return pmw3610_init(0);
}

void pmw3610_set_cpi_wrapper(uint16_t cpi) {
    pmw3610_set_cpi(0, cpi);
}

uint16_t pmw3610_get_cpi_wrapper(void) {
    return pmw3610_get_cpi(0);
}

report_mouse_t pmw3610_get_report(report_mouse_t mouse_report) {
    if (!is_initialized) {
        static uint32_t last_retry = 0;
        if (timer_elapsed32(last_retry) < 500) {
            return mouse_report;
        }
        last_retry = timer_read32();
        if (!pmw3610_init(0)) {
            return mouse_report;
        }
    }

    uint8_t buf[PMW3610_BURST_SIZE] = {0};
    if (!pmw3610_read_burst(0, PMW3610_REG_BURST_READ, buf, sizeof(buf))) {
        return mouse_report;
    }

    if (!(buf[0] & PMW3610_MOTION_BIT)) {
        return mouse_report;
    }

    uint8_t xl  = buf[PMW3610_X_L_POS];
    uint8_t yl  = buf[PMW3610_Y_L_POS];
    uint8_t xyh = buf[PMW3610_XY_H_POS];

    int16_t dx = TOINT16((xl | ((xyh & 0xF0) << 4)), 12);
    int16_t dy = TOINT16((yl | ((xyh & 0x0F) << 8)), 12);

    // PixArt Smart Algorithm for shiny/glossy trackball surfaces
    int16_t shutter = ((int16_t)(buf[PMW3610_SHUTTER_H_POS] & 0x01) << 8) + buf[PMW3610_SHUTTER_L_POS];
    if (sw_smart_flag && shutter < 45) {
        pmw3610_write(0, PMW3610_REG_SMART_MODE, 0x00);
        sw_smart_flag = false;
    } else if (!sw_smart_flag && shutter > 45) {
        pmw3610_write(0, PMW3610_REG_SMART_MODE, 0x80);
        sw_smart_flag = true;
    }

    // Clamp to symmetric [-127, 127] (or [-32767, 32767]) so POINTING_DEVICE_INVERT_X/Y
    // never overflows on INT8_MIN (-128) -> -(-128) == -128
    mouse_report.x = CONSTRAIN(dx, -MOUSE_REPORT_XY_MAX, MOUSE_REPORT_XY_MAX);
    mouse_report.y = CONSTRAIN(dy, -MOUSE_REPORT_XY_MAX, MOUSE_REPORT_XY_MAX);
    return mouse_report;
}
