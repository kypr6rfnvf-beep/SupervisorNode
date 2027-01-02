#include "NUC100Series.h"
#include "FreeRTOS.h"
#include "portmacro.h"
#include "projdefs.h"
#include "task.h"
#include "string.h"
#include <stdbool.h>
#include "semphr.h"


typedef struct {
    bool streaming;
    uint32_t rate_ms;
} telemetry_cfg_t;

static telemetry_cfg_t g_cfg = { true, 10UL };
static SemaphoreHandle_t xConfigMutex = NULL;

/* defined the RX buffer to get the command */
#define RX_BUF_MASK 63
#define RX_BUF_SIZE 64

static volatile uint8_t rx_buffer[RX_BUF_SIZE];
static volatile uint32_t rx_head = 0;
static volatile uint32_t rx_tail = 0;

/* For Watch Dog Timer*/

#define WDT_BIT_SENSOR  (1UL << 0)
#define WDT_BIT_CMD     (1UL << 1)
#define WDT_ALL_BITS    (WDT_BIT_SENSOR | WDT_BIT_CMD)

static volatile uint32_t g_wdt_heartbeats = 0;

void wdt_report_alive(uint32_t bit_mask)
{
    taskENTER_CRITICAL();
    g_wdt_heartbeats |= bit_mask;  
    taskEXIT_CRITICAL();
}

/** Pop one byte from the SPSC RX ring buffer; returns false when empty. */
static inline bool rx_pop(uint8_t *ch)
{
    if (rx_head == rx_tail)
    {
        return false;
    }

    *ch = rx_buffer[rx_tail];
    rx_tail = (rx_tail + 1U) & RX_BUF_MASK;
    return true;
}

//Direct Task Notification
static TaskHandle_t xTimerSensor = NULL;
static TaskHandle_t xUartCommand = NULL;
static TaskHandle_t xWatchdogTask = NULL;


//Configure Clock to generate a 48 MHz Clock
void SYS_Clock_Init()
{
    //Unlock System Registers
    SYS -> REGWRPROT = 0x59;
    SYS -> REGWRPROT = 0x16;
    SYS -> REGWRPROT = 0x88;

    //Enable the 12 MHz High Frequency External Crystal
    CLK -> PWRCON |= (0x01UL << 0);

    //Wait till Clock is stable
    while(!(CLK -> CLKSTATUS & (0x01UL << 0)));

    //Configure PLL Clock to generate 48 MHz clock
    CLK -> PLLCON = CLK_PLLCON_48MHz_HXT;

    //Wait till Clock is stable
    while(!(CLK -> CLKSTATUS & (0x01UL << 2)));

    //Select PLL Clock as Core Clock
    CLK -> CLKSEL0 = (CLK -> CLKSEL0 & ~(0x07UL << 0)) | (0x02UL << 0);

    SystemCoreClockUpdate();

    //Lock System Registers
    SYS -> REGWRPROT = 0x00;
}

void GPIO_Init()
{
    //Unlock System Registers
    SYS -> REGWRPROT = 0x59;
    SYS -> REGWRPROT = 0x16;
    SYS -> REGWRPROT = 0x88;

    //Configure PC.12 as GPIO pin
    SYS -> GPC_MFP &= ~(0x01UL << 12);

    //Configure PC.12 as Push Pull Output Mode
    PC -> PMD = (PC -> PMD & ~(0x03UL << 24)) | (0x01UL << 24);

    //Configure the pin as High
    PC -> DOUT |= (0x01UL << 12);

    //Unlock System Registers
    SYS -> REGWRPROT = 0x00;
}

void UART1_IRQHandler()
{
    BaseType_t xHighPriorityTaskWoken = pdFALSE;
    if(UART1 -> ISR & (0x01 << 0))
    {
        while(!(UART1 -> FSR & (0x01UL << 14)))
        {
            uint8_t ch  = (uint8_t) UART1 -> RBR ;
            uint32_t next_head = (rx_head + 1U) & RX_BUF_MASK;
            if( next_head != rx_tail )
            {
                rx_buffer[rx_head] = ch;
                rx_head = next_head;
            }
        }

        //Wake Up the Command Task
        if(xUartCommand != NULL)
        {
            vTaskNotifyGiveFromISR(xUartCommand,&xHighPriorityTaskWoken);
            portYIELD_FROM_ISR(xHighPriorityTaskWoken);
        }
    }
}

void UART1_Init()
{
    //Unlock system registers
    SYS -> REGWRPROT = 0x59;
    SYS -> REGWRPROT = 0x16;
    SYS -> REGWRPROT = 0x88;

    //Enable UART1 Gate Clock
    CLK -> APBCLK |= (0x01UL << 17);

    //Select Core Clock as UART Clock source
    CLK -> CLKSEL1 = (CLK -> CLKSEL1 & ~(0x03UL << 24)) | (0x01UL << 24);

    CLK -> CLKDIV &= ~(0x0FUL << 8);

    //Configure PB.4 (RXD) and PB.5 (TXD) as Alternate function pin
    SYS -> GPB_MFP |= (0x03UL << 4);

    //Lock system registers
    SYS -> REGWRPROT = 0x00;

    //Reset TX and RX FIFO Buffers
    UART1 -> FCR = (0x03UL << 1);

    //Configure LCR for 1 start + 8 data bits + 1 stop bits
    UART1 -> LCR = (0x03UL << 0);

    //Configure Baud Rate as 115200
    UART1 -> BAUD = 24UL;

    //Enable Receive Data Available Interrupt
    UART1 -> IER = (0x01UL << 0);

    NVIC_ClearPendingIRQ(UART1_IRQn);
    NVIC_EnableIRQ(UART1_IRQn);
}

void UART1_SendChar(uint8_t ch)
{
    while(UART1 -> FSR & (0x01UL << 23));
    UART1 -> THR = ch;
}

void UART1_SendString(const char *str)
{
    while(*str != '\0')
    {
        UART1_SendChar((uint8_t) *str );
        str++;
    }
}

void UART1_SendInt(uint32_t val)
{
    char buf[12];
    int idx = 0;

    if (val == 0UL)
    {
        UART1_SendChar('0');
        return;
    }

    while (val > 0UL)
    {
        buf[idx++] = (char)('0' + (val % 10UL));
        val /= 10UL;
    }

    while (idx > 0)
    {
        UART1_SendChar((uint8_t)buf[--idx]);
    }
}

void TMR0_IRQHandler()
{
    //Check Interrupt Flag 
    if(TIMER0 -> TISR & (0x01UL << 0))
    {
        //Clear Timer Flag
        TIMER0 -> TISR = (0x01UL << 0);

        BaseType_t xHigherPriorityTaskWoken = pdFALSE;

        //Wakes up Sensor Task through Direct Task Notification
        if( xTimerSensor != NULL )
        {
            vTaskNotifyGiveFromISR(xTimerSensor,&xHigherPriorityTaskWoken);
            portYIELD_FROM_ISR(xHigherPriorityTaskWoken);
        }  
    }
}

void Timer0_Init()
{
    //Unlock System Registers
    SYS -> REGWRPROT = 0x59;
    SYS -> REGWRPROT = 0x16;
    SYS -> REGWRPROT = 0x88;

    //Enable TIMER0 Gate Clock
    CLK -> APBCLK |= (0x01UL << 2);

    //Select Core clock as Timer Clock source
    CLK -> CLKSEL1 = (CLK -> CLKSEL1 & ~(0x07UL << 8)) | (0x02UL << 8);

    //Lock System Registers
    SYS -> REGWRPROT = 0x00;

    //Clear Stale Interrupt Flag
    TIMER0 -> TISR = (0x01UL << 0);

    //Reset Timer Counter and PreScale Register
    TIMER0 -> TCSR = (0x01UL << 26);
    while(TIMER0 -> TCSR & (0x01UL << 26));
    
    //Configure Timer for 10 ms
    TIMER0 -> TCMPR = 10000UL;

    /*
    1. Set PreScale Value as 47
    2. Enable the Timer Interrupt
    3. Configure Mode as Periodic Mode
    */
    TIMER0 -> TCSR = (47UL << 0) | (0x01UL << 29) | (0x01UL << 27);

    NVIC_ClearPendingIRQ(TMR0_IRQn);
    NVIC_EnableIRQ(TMR0_IRQn);

    TIMER0 -> TCSR |= (0x01UL << 30);
}

void ADC_Init()
{
    //Unlock System Registers
    SYS -> REGWRPROT = 0x59;
    SYS -> REGWRPROT = 0x16;
    SYS -> REGWRPROT = 0x88;

    //Enabling ADC Pheripheral Gate Clock
    CLK -> APBCLK |= (0x01UL << 28);

    //Selecting PLL Clock as ADC Clock (48 MHz)
    CLK -> CLKSEL1 = (CLK -> CLKSEL1 & ~(0x03UL << 2)) | (0x01UL << 2);

    /* Set ADC_N = 23 -> divide by 24 (bits [23:16]) */
    CLK->CLKDIV = (CLK->CLKDIV & ~(0xFFUL << 16)) | (23UL << 16);

    /* 1. Select ADC7 on PA.7 (ensure EBI_EN, PA7_S21, PA7_SC1DAT are 0) */
    SYS->ALT_MFP  &= ~((0x01UL << 11) | (0x01UL << 2));
    SYS->ALT_MFP1 &= ~(0x01UL << 6);
    SYS->GPA_MFP  |= (0x01UL << 7);

    /* 2. Disable digital input path on PA.7 (bit 16 + 7 = 23) */
    PA->OFFD |= (0x01UL << 23);

    /* 3. Set PA.7 to Input mode (PMD7 = 00 at bits [15:14]) */
    PA->PMD &= ~(0x03UL << 14);

    //Lock System Registers
    SYS -> REGWRPROT = 0x00;

    /* Clear the stale ADC Flag */
    ADC -> ADSR = (0x01UL << 0);

    ADC -> ADCHER = (0x01UL << 7);

    ADC -> ADCR = (0x01UL << 0) | (0x00UL << 2);
    
    for (volatile uint32_t i = 0; i < 1000UL; i++)
    {
        __NOP();
    }
}

void sensorTask(void *pvParameters)
{
    (void) pvParameters;
    uint16_t seq_id = 0;
    telemetry_cfg_t ceg;
    Timer0_Init();
    for(;;)
    {
        uint32_t notified = ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(100));

        xSemaphoreTake(xConfigMutex, portMAX_DELAY);
        ceg = g_cfg;
        xSemaphoreGive(xConfigMutex);

        wdt_report_alive(WDT_BIT_SENSOR);

        if (notified == 0UL || !ceg.streaming) continue;

        ADC -> ADCR |= (0x01UL << 11);               /* ADST = 1 */
        while (!(ADC -> ADSR & (0x01UL << 0)));      /* Wait for ADF */
        ADC -> ADSR = (0x01UL << 0);                 /* Clear ADF (W1C) */
        uint32_t sampled_value = ADC -> ADDR[7] & 0xFFFUL;

        uint32_t ts = (uint32_t)xTaskGetTickCount();

        UART1_SendString("seq=");
        UART1_SendInt((uint32_t)seq_id++);
        UART1_SendString(",ts=");
        UART1_SendInt(ts);
        UART1_SendString(",val=");
        UART1_SendInt(sampled_value);
        UART1_SendString("\r\n");
    }
}

static bool str_eq(const char *a, const char *b)
{
    while (*a && (*a == *b))
    {
        a++;
        b++;
    }
    return (*a == *b);
}

static bool parse_rate_cmd(const char *cmd, uint32_t *out_ms)
{
    const char prefix[] = "rate ";
    for (uint32_t i = 0; i < 5UL; i++)
    {
        if (cmd[i] != prefix[i])
            return false;
    }

    const char *p = cmd + 5;
    if (*p < '0' || *p > '9')
        return false;

    uint32_t val = 0;
    while (*p >= '0' && *p <= '9')
    {
        val = (val * 10UL) + (uint32_t)(*p - '0');
        if (val > 10000UL)
            return false;
        p++;
    }

    if (*p != '\0' || val == 0UL)
        return false;

    *out_ms = val;
    return true;
}

void commandTask(void *pvParameters)
{
    (void) pvParameters;
    char cmd_buf[32];
    uint8_t cmd_len = 0;
    uint8_t ch;

    for (;;)
    {
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(100));

        while (rx_pop(&ch))
        {
            UART1_SendChar(ch);

            if (ch != '\r' && ch != '\n')
            {
                if (cmd_len < sizeof(cmd_buf) - 1U)
                    cmd_buf[cmd_len++] = (char)ch;
                continue;
            }

            if (cmd_len == 0U)
                continue;

            cmd_buf[cmd_len] = '\0';
            cmd_len = 0U;
            UART1_SendString("\r\n");

            uint32_t new_rate = 0;
            if (str_eq(cmd_buf, "on") || str_eq(cmd_buf, "ON"))
            {
                xSemaphoreTake(xConfigMutex, portMAX_DELAY);
                g_cfg.streaming = true;
                xSemaphoreGive(xConfigMutex);
            }
            else if (str_eq(cmd_buf, "off") || str_eq(cmd_buf, "OFF"))
            {
                xSemaphoreTake(xConfigMutex, portMAX_DELAY);
                g_cfg.streaming = false;
                xSemaphoreGive(xConfigMutex);
            }
            else if (parse_rate_cmd(cmd_buf, &new_rate))
            {
                xSemaphoreTake(xConfigMutex, portMAX_DELAY);
                g_cfg.rate_ms = new_rate;
                xSemaphoreGive(xConfigMutex);

                TIMER0 -> TCSR = (0x01UL << 26);
                while (TIMER0 -> TCSR & (0x01UL << 26));
                TIMER0 -> TCMPR = new_rate * 1000UL;
                TIMER0 -> TCSR = (47UL << 0) | (0x01UL << 29) | (0x01UL << 27) | (0x01UL << 30);
            }
            else if(str_eq(cmd_buf,"hang") || str_eq(cmd_buf,"HANG"))
            {
                for(;;)
                {

                }
            }
            else if(str_eq(cmd_buf,"status") || str_eq(cmd_buf,"STATUS"))
            {
                UBaseType_t s_hwm = uxTaskGetStackHighWaterMark(xTimerSensor);
                UBaseType_t c_hwm = uxTaskGetStackHighWaterMark(xUartCommand);
                UBaseType_t w_hwm = uxTaskGetStackHighWaterMark(xWatchdogTask);
                size_t heap_free  = xPortGetFreeHeapSize();
                size_t heap_min   = xPortGetMinimumEverFreeHeapSize();

                UART1_SendString("[MEM] stack_free_w: sensor=");
                UART1_SendInt((uint32_t)s_hwm);
                UART1_SendString(" cmd=");
                UART1_SendInt((uint32_t)c_hwm);
                UART1_SendString(" wdt=");
                UART1_SendInt((uint32_t)w_hwm);
                UART1_SendString(" | heap_B: free=");
                UART1_SendInt((uint32_t)heap_free);
                UART1_SendString(" min=");
                UART1_SendInt((uint32_t)heap_min);
                UART1_SendString("\r\n");
            }
        }

        wdt_report_alive(WDT_BIT_CMD);
    }
}

// Configure Watchdog Timer (~409.6 ms timeout + 1.8 ms reset delay at 10 kHz LIRC)
void WDT_Init()
{
    //Unlock System Registers
    SYS -> REGWRPROT = 0x59;
    SYS -> REGWRPROT = 0x16;
    SYS -> REGWRPROT = 0x88;

    CLK->PWRCON |= (0x01UL << 3);                  // Enable 10 kHz LIRC
    while (!(CLK->CLKSTATUS & (0x01UL << 3)));     // Wait for LIRC stable

    //Enable the WDT gate Clock
    CLK -> APBCLK |= (0x01UL << 0);

    //Select 10 KHz Low Frequency Internal Clock
    CLK -> CLKSEL1 = (CLK -> CLKSEL1 & ~(0x03UL << 0)) | (0x03UL << 0);

    // Set WDT reset delay period to 18 * WDT_CLK (WTRDSEL = 0b10)
    WDT -> WTCRALT = (0x02UL << 0);

    // Enable WDT (WTE), enable reset on timeout (WTRE), and set timeout to 2^12 * WDT_CLK (WTIS = 0b100)
    WDT -> WTCR = (0x01UL << 1) | (0x01UL << 7) | (0x04UL << 8);

    //Lock System Registers
    SYS -> REGWRPROT = 0x00;
}

void WDT_Kick()
{
    taskENTER_CRITICAL();
    //Unlock system Registers
    SYS -> REGWRPROT = 0x59;
    SYS -> REGWRPROT = 0x16;
    SYS -> REGWRPROT = 0x88;

    WDT -> WTCR = (WDT -> WTCR & ~((0x01UL << 5) | (0X01UL << 3) | (0x01UL << 2))) | (0x01UL << 0);

    //Lock System registers
    SYS -> REGWRPROT = 0x00;
    taskEXIT_CRITICAL();
}

void watchdogTask(void *pvParameters)
{
    (void) pvParameters;

    for (;;)
    {
        vTaskDelay(pdMS_TO_TICKS(150));

        bool all_alive = false;
        taskENTER_CRITICAL();
        if ((g_wdt_heartbeats & WDT_ALL_BITS) == WDT_ALL_BITS)
        {
            g_wdt_heartbeats = 0;
            all_alive = true;
        }
        taskEXIT_CRITICAL();

        if (all_alive)
        {
            WDT_Kick();
        }
    }
}

int main(void)
{
    SYS_Clock_Init();
    GPIO_Init();
    UART1_Init();

    if (WDT->WTCR & (0x01UL << 2))
    {
        UART1_SendString("[BOOT] WDT reset detected\r\n");
        SYS -> REGWRPROT = 0x59;
        SYS -> REGWRPROT = 0x16;
        SYS -> REGWRPROT = 0x88;
        WDT -> WTCR = (WDT -> WTCR & ~((0x01UL << 5) | (0x01UL << 3))) | (0x01UL << 2);
        SYS -> REGWRPROT = 0x00;
    }

    ADC_Init();

    xConfigMutex = xSemaphoreCreateMutex();

    //FreeRTOS Task Creation
    xTaskCreate(sensorTask,"sensorTask",128,NULL,1,&xTimerSensor);
    
    xTaskCreate(commandTask,"commandTask",128,NULL,2,&xUartCommand);

    xTaskCreate(watchdogTask,"watchdogTask",128,NULL,1,&xWatchdogTask);

    WDT_Init();

    //FreeRTOS Run
    vTaskStartScheduler();
    while(1)
    {

    }
}