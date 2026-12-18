
#include "SL_QSPI.h"
#include "cmsis_compiler.h"
#include "irq_map.h"
#include "vic.h"

uint8_t SET_QIO_MODE_CMD = 0x38;

uint32_t SPI_READ_JEDIC(SL_AHB_QSPI_TypeDef *SL_AHB_QSPI);
int SPI_STARTUP(SL_AHB_QSPI_TypeDef *SL_AHB_QSPI);
void SPI_WAIT_BUSY(SL_AHB_QSPI_TypeDef *SL_AHB_QSPI);
void SPI_RESET(SL_AHB_QSPI_TypeDef *SL_AHB_QSPI);
void SET_QPI_MODE(SL_AHB_QSPI_TypeDef *SL_AHB_QSPI);
void QPI_READ_WORDS_no_data(SL_AHB_QSPI_TypeDef *SL_AHB_QSPI, uint32_t addr, uint8_t n_words, uint32_t n_dummy, uint8_t cont_read);
void QPI_SET_CONT_READ(SL_AHB_QSPI_TypeDef *SL_AHB_QSPI);
void QPI_SET_CONT_READ_MICRON(SL_AHB_QSPI_TypeDef *SL_AHB_QSPI);
void QPI_SET_AHB_MODE(SL_AHB_QSPI_TypeDef *SL_AHB_QSPI);
void QSPI_FINISHED_IRQHandler(void);

void CACHE_STARTUP(CG092_TypeDef *CACHE);

void CACHE_STARTUP(CG092_TypeDef *CACHE){
    CACHE->CCR=0;
    CACHE->CCR=0x1; //DON'T USE PREFETCH
    while(((CACHE->SR)&0x3) != 2){;}
}

int SPI_STARTUP(SL_AHB_QSPI_TypeDef *SL_AHB_QSPI){
    vic_initialisation(QSPI_INTR,&QSPI_FINISHED_IRQHandler);
    __enable_irq();
    SL_AHB_QSPI->CLK_DIV=2;
    uint32_t ID;
    // Check first if warm reset
    if(SL_AHB_QSPI->CTRL == 0){
        // Reset SPI device
        SPI_RESET(SL_AHB_QSPI);
        ID=SPI_READ_JEDIC(SL_AHB_QSPI);
        if((ID==0xFFFFFFFF)||(ID==0x00000000)){
            // Flash device may not have reset and so will miss any SPI commands
            SL_AHB_QSPI->CTRL |= SL_AHB_QSPI_CTRL_QIO_Msk; // Set back to SPI mode after reset
            SPI_RESET(SL_AHB_QSPI);
            SL_AHB_QSPI->CTRL ^= SL_AHB_QSPI_CTRL_QIO_Msk; // Set back to SPI mode after reset
            ID=SPI_READ_JEDIC(SL_AHB_QSPI);
            
            if((ID==0xFFFFFFFF)||(ID==0x00000000)){
                // Still nothing responding
                return 1;
            }
        } 
        
        if((ID&0xFF)!=0xBF){
            SET_QIO_MODE_CMD = 0x35;
            SL_AHB_QSPI->AHB_CMD = (8<<SL_AHB_QSPI_SPI_CMD_N_Dummy_Pos) + 0x0B;
            SET_QPI_MODE(SL_AHB_QSPI);
            QPI_SET_CONT_READ_MICRON(SL_AHB_QSPI);
            QPI_READ_WORDS_no_data(SL_AHB_QSPI, 0x00000000, 1, 10, 0);
            SL_AHB_QSPI->CTRL |= (1<<25);
            QPI_READ_WORDS_no_data(SL_AHB_QSPI, 0x00001000, 1, 8, 1);
            QPI_SET_AHB_MODE(SL_AHB_QSPI);        
        } else{
            SL_AHB_QSPI->AHB_CMD = (4<<SL_AHB_QSPI_SPI_CMD_N_Dummy_Pos) + 0x0B;
            SET_QPI_MODE(SL_AHB_QSPI);
            QPI_READ_WORDS_no_data(SL_AHB_QSPI, 0x00000000, 1, 6, 0);
            QPI_SET_CONT_READ(SL_AHB_QSPI);
            QPI_READ_WORDS_no_data(SL_AHB_QSPI, 0x00001000, 1, 4, 1);
            QPI_SET_AHB_MODE(SL_AHB_QSPI);        
        }
        __disable_irq();
        return 0;
    }
    else {
        __disable_irq();
        return 0;
    }
}

void QPI_SET_CONT_READ(SL_AHB_QSPI_TypeDef *SL_AHB_QSPI){
    SL_AHB_QSPI->CTRL |= (1<<25);
}

void QPI_SET_CONT_READ_MICRON(SL_AHB_QSPI_TypeDef *SL_AHB_QSPI){
    uint32_t CMD=0;
    // Write Enable
    SL_AHB_QSPI->SPI_CMD = 0x06;
    SL_AHB_QSPI->SPI_CMD = 0x106;
    SPI_WAIT_BUSY(SL_AHB_QSPI);

    // Write to volatile register
    SL_AHB_QSPI->WRITE_DATA[0]=0xF3;
    CMD = 0x81;
    CMD |= SL_AHB_QSPI_SPI_CMD_Wr_Enable_Msk;
    SL_AHB_QSPI->SPI_CMD = CMD;
    SL_AHB_QSPI->SPI_CMD |= SL_AHB_QSPI_SPI_CMD_Enable_Msk;
    SPI_WAIT_BUSY(SL_AHB_QSPI);

    // Write disable
    SL_AHB_QSPI->SPI_CMD = 0x04;
    SL_AHB_QSPI->SPI_CMD = 0x104;
    SPI_WAIT_BUSY(SL_AHB_QSPI);
}

void QPI_SET_AHB_MODE(SL_AHB_QSPI_TypeDef *SL_AHB_QSPI){
    SL_AHB_QSPI->CTRL |= (1<<8);
}

void SPI_WAIT_BUSY(SL_AHB_QSPI_TypeDef *SL_AHB_QSPI){
    //while(((SL_AHB_QSPI->STATUS)&SL_AHB_QSPI_STATUS_Busy_Msk)!=1){;}
    //while(((SL_AHB_QSPI->STATUS)&SL_AHB_QSPI_STATUS_Busy_Msk)!=0){;}
    __WFI();
}

void SPI_RESET(SL_AHB_QSPI_TypeDef *SL_AHB_QSPI){
    SL_AHB_QSPI->SPI_CMD = 0x66;
    SL_AHB_QSPI->SPI_CMD = 0x166;
    SPI_WAIT_BUSY(SL_AHB_QSPI);
    SL_AHB_QSPI->SPI_CMD = 0x99;
    SL_AHB_QSPI->SPI_CMD = 0x199;
    SPI_WAIT_BUSY(SL_AHB_QSPI);
}

uint32_t SPI_READ_JEDIC(SL_AHB_QSPI_TypeDef *SL_AHB_QSPI){
    SL_AHB_QSPI->SPI_CMD = 0x0003009F;
    SL_AHB_QSPI->SPI_CMD = 0x0003039F;
    SPI_WAIT_BUSY(SL_AHB_QSPI);
    return SL_AHB_QSPI->READ_DATA[0];
}

void QPI_READ_WORDS_no_data(SL_AHB_QSPI_TypeDef *SL_AHB_QSPI, uint32_t addr, uint8_t n_words, uint32_t n_dummy, uint8_t cont_read){
    uint32_t CMD = 0;

    SL_AHB_QSPI->SPI_ADDR = addr;

    if(cont_read==0){
        SL_AHB_QSPI->CTRL |= SL_AHB_QSPI_CTRL_Cont_Rd_Msk;
        SL_AHB_QSPI->CTRL |= (SL_AHB_QSPI_CTRL_Mode_Code_Msk & (0xA0<<16));
    }
    CMD |= (SL_AHB_QSPI_SPI_CMD_N_Dummy_Msk & (n_dummy<<12));
    CMD |= 0x0B;
    CMD |= SL_AHB_QSPI_SPI_CMD_Rd_Enable_Msk;
    CMD |= SL_AHB_QSPI_SPI_CMD_Addr_Enable_Msk;
    CMD |= (SL_AHB_QSPI_SPI_CMD_N_RW_Bytes_Msk & (n_words << 16));
    SL_AHB_QSPI->SPI_CMD = CMD;

    SL_AHB_QSPI->SPI_CMD |= SL_AHB_QSPI_SPI_CMD_Enable_Msk;

    SPI_WAIT_BUSY(SL_AHB_QSPI);

}

void SET_QPI_MODE(SL_AHB_QSPI_TypeDef *SL_AHB_QSPI){
    SL_AHB_QSPI->SPI_CMD = SET_QIO_MODE_CMD;
    SL_AHB_QSPI->SPI_CMD = 0x100 + SET_QIO_MODE_CMD;
    SPI_WAIT_BUSY(SL_AHB_QSPI);
    SL_AHB_QSPI->CTRL |= SL_AHB_QSPI_CTRL_QIO_Msk;
}

void QSPI_FINISHED_IRQHandler(void){
	__asm volatile("stmdb	sp!,{r0-r3,r12,lr}");		// state save from compiled code
    SL_QSPI->STATUS=0x100;
    VIC_AD->VICAddress=0x0; // clear interrupt in VIC
	__asm volatile("ldmia	sp!,{r0-r3,r12,lr}	");	// state restore from compiled code
	__asm volatile("subs	pc, lr, #4");			// adjust return
    return;
}