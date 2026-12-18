#include <zephyr/kernel.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/counter.h>
#include <zephyr/irq.h>

#include <stm32_ll_exti.h>
#include <stm32_ll_gpio.h>
#include <stm32_ll_tim.h>

#define BIT_US          16U // bit
#define GAP_BITS        16U
#define GAP_MIN_BITS    12U
#define ACQUISITION_MS  60000U

#define HEADER_SIZE     2U
#define PAYLOAD_SIZE    12U
#define FRAME_SIZE      (HEADER_SIZE + PAYLOAD_SIZE)
#define FRAME_SLOTS     (GAP_BITS + FRAME_SIZE * 8U)

#define DATA_NODE       DT_PATH(zephyr_user)
#define TIMER_NODE      DT_NODELABEL(t_bit)

#define DATA_MASK BIT(DT_GPIO_PIN(DATA_NODE, data_gpios))

#define DATA_PORT \
    ((GPIO_TypeDef *)DT_REG_ADDR(DT_GPIO_CTLR(DATA_NODE, data_gpios)))

#define TIMESTAMP \
    ((TIM_TypeDef *)DT_REG_ADDR(DT_PARENT(TIMER_NODE)))

static const struct gpio_dt_spec data =
    GPIO_DT_SPEC_GET(DATA_NODE, data_gpios);

static const struct device *timer =
    DEVICE_DT_GET(TIMER_NODE);

/* Expected frame content */

static const uint8_t header[] = {
    0x55, 0xD3
};

static const uint8_t expected_payload[PAYLOAD_SIZE] = {
    0xFF, 0x16, 0xC1,
    0xFF, 0x16, 0xC1,
    0xFF, 0x16, 0xC1,
    0xFF, 0x16, 0xC1,
};

/* Reception statistics */

static struct {
    uint32_t good;
    uint32_t bad;
    uint32_t gaps;
    uint32_t timing;
    uint32_t preamble;
    uint32_t sfd;
    uint32_t bit_errors;
} stats;

/* Decoder variables */

static bool receiving;
static bool edge_initialized;

static uint8_t previous_level;
static uint8_t current_byte;
static uint8_t bit_count;
static uint8_t byte_index;

static uint32_t frame_bit_errors;
static uint32_t bit_ticks;
static uint32_t last_ticks;

/* Circular edge buffer */

#define EDGE_BUFFER_SIZE 1024U

static struct {
    uint32_t ticks;
    uint8_t level;
} edges[EDGE_BUFFER_SIZE];

static volatile uint32_t edge_head;
static volatile uint32_t edge_tail;
static volatile uint32_t edge_overflows;


/* Reset frame decoder */

static void reset_decoder(void)
{
    receiving = false;
    current_byte = 0;
    bit_count = 0;
    byte_index = 0;
    frame_bit_errors = 0;
}


/* Process one decoded bit */

static void process_bit(uint8_t level)
{
    current_byte = (current_byte << 1) | level;

    if (++bit_count != 8U) {
        return;
    }

    uint8_t value = current_byte;

    current_byte = 0;
    bit_count = 0;

    /* Check preamble and SFD */

    if (byte_index < HEADER_SIZE) {

        if (value != header[byte_index]) {

            if (byte_index == 0U) {
                stats.preamble++;
            } else {
                stats.sfd++;
            }

            reset_decoder();
            return;
        }
    }

    /* Check payload */

    else {

        uint8_t payload_index = byte_index - HEADER_SIZE;

        uint8_t diff =
            value ^ expected_payload[payload_index];

        /* Count incorrect bits */

        while (diff != 0U) {
            frame_bit_errors++;
            diff &= diff - 1U;
        }
    }

    /* End of frame */

    if (++byte_index == FRAME_SIZE) {

        if (frame_bit_errors == 0U) {

            stats.good++;

        } else {

            stats.bad++;
            stats.bit_errors += frame_bit_errors;
        }

        reset_decoder();
    }
}


/* Process the duration between two GPIO edges */

static void process_edge(uint8_t level, uint32_t duration)
{
    uint8_t previous = previous_level;

    previous_level = level;

    /* Invalid edge */

    if (level == previous) {

        if (receiving) {
            stats.timing++;
            reset_decoder();
        }

        return;
    }

    /* Convert duration into number of bits */

    uint32_t bits =
        (duration + bit_ticks / 2U) / bit_ticks;

    /* Detect a long HIGH interval */

    bool gap =
        previous != 0U && bits >= GAP_MIN_BITS;

    if (receiving) {

        unsigned int remaining =
            (FRAME_SIZE - byte_index) * 8U - bit_count;

        unsigned int count = bits;

        /*
         * The final HIGH payload bit merges
         * with the following HIGH gap.
         */

        if (gap && bits == remaining + GAP_BITS) {

            count = remaining;

        } else if (gap || bits == 0U || bits > remaining) {

            stats.timing++;
            reset_decoder();
            count = 0;
        }

        /* Reconstruct consecutive identical bits */

        for (unsigned int i = 0; i < count && receiving; i++) {

            process_bit(previous);
        }
    }

    /* Synchronize on the beginning of a new frame */

    if (!receiving && gap && level == 0U) {

        stats.gaps++;
        receiving = true;
    }
}


/* GPIO edge interrupt */

static void edge_irq(const void *unused)
{
    ARG_UNUSED(unused);

    if (!LL_EXTI_IsActiveFlag_0_31(DATA_MASK)) {
        return;
    }

    LL_EXTI_ClearFlag_0_31(DATA_MASK);

    uint32_t now = LL_TIM_GetCounter(TIMESTAMP);

    uint8_t level =
        LL_GPIO_IsInputPinSet(DATA_PORT, DATA_MASK);

    uint32_t head = edge_head;

    /* Check buffer capacity */

    if (head - edge_tail >= EDGE_BUFFER_SIZE) {

        edge_overflows++;
        return;
    }

    /* Store timestamp and GPIO level */

    edges[head & (EDGE_BUFFER_SIZE - 1U)].ticks = now;

    edges[head & (EDGE_BUFFER_SIZE - 1U)].level = level;

    __DMB();

    edge_head = head + 1U;
}


/* Main application */

int main(void)
{
    BUILD_ASSERT(DT_GPIO_PIN(DATA_NODE, data_gpios) == 9);

    BUILD_ASSERT(
        DT_GPIO_FLAGS(DATA_NODE, data_gpios) == GPIO_ACTIVE_HIGH
    );

    BUILD_ASSERT(
        DT_REG_ADDR(DT_PARENT(TIMER_NODE)) == TIM2_BASE
    );

    BUILD_ASSERT(
        (EDGE_BUFFER_SIZE & (EDGE_BUFFER_SIZE - 1U)) == 0U
    );

    if (!gpio_is_ready_dt(&data) || !device_is_ready(timer)) {

        printk("RX OOK: GPIO ou timer indisponible\n");

        return -ENODEV;
    }

    /* Configure GPIO */

    int ret = gpio_pin_configure_dt(
        &data,
        GPIO_INPUT | GPIO_PULL_UP
    );

    if (ret < 0) {
        goto error;
    }

    /* Configure TIM2 as free-running counter */

    const struct counter_top_cfg cfg = {
        .ticks = counter_get_max_top_value(timer)
    };

    ret = counter_set_top_value(timer, &cfg);

    if (ret < 0) {
        goto error;
    }

    bit_ticks = counter_us_to_ticks(timer, BIT_US);

    if (bit_ticks == 0U) {
        return -EINVAL;
    }

    /* Configure EXTI on both edges */

    ret = gpio_pin_interrupt_configure_dt(
        &data,
        GPIO_INT_EDGE_BOTH
    );

    if (ret < 0) {
        goto error;
    }

    irq_disable(EXTI9_5_IRQn);

    ret = irq_connect_dynamic(
        EXTI9_5_IRQn,
        0,
        edge_irq,
        NULL,
        IRQ_ZERO_LATENCY
    );

    if (ret < 0) {
        goto error;
    }

    printk("RX OOK pret\n"
           "PA9, bit %u us, payload %u octets\n"
           "Debut reception pendant %u ms...\n",
           BIT_US,
           PAYLOAD_SIZE,
           ACQUISITION_MS);

    /* Start TIM2 */

    ret = counter_start(timer);

    if (ret < 0) {
        goto error;
    }

    reset_decoder();

    LL_EXTI_ClearFlag_0_31(DATA_MASK);

    last_ticks = LL_TIM_GetCounter(TIMESTAMP);

    previous_level =
        LL_GPIO_IsInputPinSet(DATA_PORT, DATA_MASK);

    edge_initialized = false;

    uint32_t start = k_uptime_get_32();

    irq_enable(EXTI9_5_IRQn);

    uint32_t seen_overflows = 0;

    /* Acquisition loop */

    do {

        for (unsigned int batch = 0; batch < 128U; batch++) {

            /* Recover after buffer overflow */

            if (seen_overflows != edge_overflows) {

                seen_overflows = edge_overflows;

                edge_tail = edge_head;

                reset_decoder();

                edge_initialized = false;
            }

            uint32_t tail = edge_tail;

            if (tail == edge_head) {
                break;
            }

            __DMB();

            uint32_t now =
                edges[tail & (EDGE_BUFFER_SIZE - 1U)].ticks;

            uint8_t level =
                edges[tail & (EDGE_BUFFER_SIZE - 1U)].level;

            __DMB();

            edge_tail = tail + 1U;

            uint32_t duration = now - last_ticks;

            last_ticks = now;

            if (!edge_initialized) {

                previous_level = level;

                edge_initialized = true;

            } else {

                process_edge(level, duration);
            }
        }

    } while (k_uptime_get_32() - start < ACQUISITION_MS);


    /* Stop acquisition */

    irq_disable(EXTI9_5_IRQn);

    uint32_t elapsed = k_uptime_get_32() - start;

    gpio_pin_interrupt_configure_dt(
        &data,
        GPIO_INT_DISABLE
    );

    counter_stop(timer);


    /* Calculate statistics */

    uint32_t complete = stats.good + stats.bad;

    uint32_t goodput =
        (uint64_t)stats.good * PAYLOAD_SIZE * 8000U / elapsed;

    uint32_t expected =
        (uint64_t)elapsed * 1000U /
        (FRAME_SLOTS * BIT_US);


    /* Display results */

    printk("\nReception OOK terminee\n"
           "Duree                : %u ms\n"
           "Bit                  : %u us\n"
           "Debit logique        : %u bit/s\n"
           "Trames attendues est.: %u\n"
           "GAP detectes         : %u\n"
           "Trames completes     : %u\n"
           "Trames correctes     : %u\n"
           "Payloads incorrects  : %u\n"
           "Erreurs duree/fronts : %u\n"
           "Erreurs preambule    : %u\n"
           "Erreurs SFD          : %u\n"
           "Buffer debordements  : %u\n"
           "Bits payload errones : %u\n"
           "Debit utile          : %u bit/s\n",
           elapsed,
           BIT_US,
           1000000U / BIT_US,
           expected,
           stats.gaps,
           complete,
           stats.good,
           stats.bad,
           stats.timing,
           stats.preamble,
           stats.sfd,
           edge_overflows,
           stats.bit_errors,
           goodput);

    return 0;

error:

    printk("RX OOK: erreur initialisation %d\n", ret);

    return ret;
}