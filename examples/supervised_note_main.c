#include "NUC100Series.h"
#include "FreeRTOS.h"
#include "task.h"

//Direct Task Notification
static TaskHandle_t xTimerSensor = NULL;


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
    Timer0_Init();
    for(;;)
    {
        if (ulTaskNotifyTake(pdTRUE, portMAX_DELAY) > 0UL)
        {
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
}


int main(void)
{
    SYS_Clock_Init();
    GPIO_Init();
    UART1_Init();
    ADC_Init();

    //FreeRTOS Task Creation
    xTaskCreate(sensorTask,"sensorTask",128,NULL,1,&xTimerSensor);

    //FreeRTOS Run
    vTaskStartScheduler();
    while(1)
    {

    }
}