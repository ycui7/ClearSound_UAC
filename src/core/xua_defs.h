// Copyright 2021-2024 XMOS LIMITED.
// This Software is subject to the terms of the XMOS Public Licence: Version 1.
/**
 * @file       xua_conf.h
 * @brief      Defines relating to device configuration and customisation.
 *             For xCORE.ai eXplorer
 */
#ifndef _XUA_CONF_H_
#define _XUA_CONF_H_

#include "../../../shared/version.h"

/*
 * Device configuration option defines to override default defines found in lib_xua/api/xua_conf_default.h
 *
 * Build can be customised but changing and adding defines here
 *
 * Note, we check if they are already defined in Makefile
 */

/* Port defines - items missing from XN file */
#define PORT_I2S_DAC0      PORT_I2S_DAC_DATA /* Name conversion from XN file */
#define PORT_I2S_ADC0      PORT_I2S_ADC_DATA /* Name conversion From XN file */
/* Second ADC data input (pin 32, X1D13/1F). The loopback rework jumps DAC data
 * to this pin, so the tap can read transmitted words back from a pin instead of
 * copying them in firmware. Declared as its own port on purpose: adding it to
 * I2S_WIRES_ADC would create extra audio channels and change the USB descriptor. */
#define PORT_I2S_ADC1_LB   PORT_I2S_ADC_DATA_1
#define PORT_MCLK_IN_USB   XS1_PORT_1D
#define PORT_MCLK_COUNT    XS1_PORT_16B

/* Tile defines */
#define AUDIO_IO_TILE      (1)
#define XUD_TILE           (0)

/* Mixer core disabled by default */
#ifndef MIXER
#define MIXER              (0)
#endif

/* PCM in-line DSP (linear-phase bass shelf). OFF by default: zero footprint. */
#ifndef PCM_DSP_EN
#define PCM_DSP_EN         (0)
#endif

/* Mixing disabled by default */
#ifndef MAX_MIX_COUNT
#define MAX_MIX_COUNT      (0)
#endif

/* Board is self-powered i.e. not USB bus-powered */
#define SELF_POWERED       (0)

/* Enable/Disable MIDI.
 *
 * ON for this product: the SCPI diagnostic interface rides USB-MIDI
 * (csd_diag_midi.xc), and MIDI here is a USB class only -- the board has no
 * physical MIDI ports, so the ports/clock handed to the task are null and the
 * only MIDI entity is the bulk endpoint.
 *
 * This MUST be set in this header rather than by a -DMIDI on the command line.
 * The USB configuration descriptor is assembled inside lib_xua
 * (core/endpoint0), whose translation units are compiled with the library's
 * flags, not the app's: a -D that reaches only the app target leaves MIDI
 * undefined where the descriptors are built, and the device enumerates with
 * the Audio interfaces and no MIDI class -- the task then links, is priced,
 * and can never be reached by a host. Verified the hard way: with -DMIDI=1 on
 * the app only, lsusb showed 6 interfaces, all Audio. */
#ifndef MIDI
#define MIDI (1)
#endif

/* Enable/Disable S/PDIF output - Default is S/PDIF off */
#ifndef XUA_SPDIF_TX_EN
#define XUA_SPDIF_TX_EN    (0)
#endif

/* Enable/Disable S/PDIF input - Default is S/PDIF off */
#ifndef XUA_SPDIF_RX_EN
#define XUA_SPDIF_RX_EN    (0)
#endif

/* Enable/Disable ADAT output - Default is ADAT off */
#ifndef XUA_ADAT_TX_EN
#define XUA_ADAT_TX_EN     (0)
#endif

/* Enable/Disable ADAT input - Default is ADAT off */
#ifndef XUA_ADAT_RX_EN
#define XUA_ADAT_RX_EN     (0)
#endif

///* Number of DSD chans to DAC */
//#ifndef DSD_CHANS_DAC
//#define DSD_CHANS_DAC      (2)
//#endif

//#ifndef NATIVE_DSD
//#define NATIVE_DSD         (1)
//#endif

/* Number of I2S chans to DAC */
#ifndef I2S_CHANS_DAC
#define I2S_CHANS_DAC      (2)
#endif

/* Number of I2S chans from ADC */
#ifndef I2S_CHANS_ADC
#define I2S_CHANS_ADC      (2)
#endif

/* Master clock defines (in Hz) */
#define MCLK_441           (512*44100*2)   /* 44.1, 88.2 etc */
#define MCLK_48            (512*48000*2)   /* 48, 96 etc */

/* Maximum frequency device runs at */
#ifndef MAX_FREQ
#if defined(CSD_CLOCK_600MHZ) && (CSD_CLOCK_600MHZ)
#define MAX_FREQ           (192000)
#else
#define MAX_FREQ           (384000)
#endif
#endif

//:
/***** Defines relating to USB descriptors etc *****/
//:usb_defs
#define VENDOR_ID		(0x20B1) /* XMOS VID */
#define PID_AUDIO_2		(0x0018)
#define PID_AUDIO_1		(0x0019)

#ifndef DFU_PID
    #if (AUDIO_CLASS == 1)
        #define DFU_PID             (0xD000 + PID_AUDIO_1)
    #else
        #define DFU_PID             (0xD000 + PID_AUDIO_2)
    #endif
#endif

#ifdef SPECIALTYCIRCUITS_RELEASE
#define VENDOR_STR		"SpecialtyCircuits LLC"
#define PRODUCT_STR_A2	"ClearSound DAC (UAC2.0)"
#define PRODUCT_STR_A1	"ClearSound DAC (UAC1.0)"
#define SERIAL_STR      "UHA3-000-001"
#else
#define VENDOR_STR		"XMOS"
#define PRODUCT_STR_A2	"XMOS (UAC2.0)"
#define PRODUCT_STR_A1	"XMOS (UAC1.0)"
#define SERIAL_STR      "123456789"
#endif

#define OUTPUT_VOLUME_CONTROL       (1)
#define INPUT_VOLUME_CONTROL        (1)

//  Default: 0x40 (0.5db). The resolution of the volume control in db as a 8.8 fixed point number
#ifndef VOLUME_RES
#define VOLUME_RES                  (0x0040)  
#endif 
                                            
//  Default: 0xD000 (-48db). The minimum volume setting. This is a signed 8.8 fixed point number.
#ifndef MIN_VOLUME
#define MIN_VOLUME                  (0xD000)    
#endif

//  Default: 0x0000 (0db). The maximum volume setting. This is a signed 8.8 fixed point number.
#ifndef MAX_VOLUME
#define MAX_VOLUME                  (0x0000)    
#endif

/* Enable/Disable example HID code */
#ifndef HID_CONTROLS
#define HID_CONTROLS       (0)
#endif

//#define FL_QUADDEVICE_AT25FF321A \
//{ \
//    0,                      /* UNKNOWN */ \
//    256,                    /* page size */ \
//    8192,                  /* num pages */ \
//    3,                      /* address size */ \
//    3,                      /* log2 clock divider */ \
//    0x9F,                   /* QSPI_RDID */ \
//    0,                      /* id dummy bytes */ \
//    3,                      /* id size in bytes */ \
//    0x1F4708,               /* device id */ \
//    0x20,                   /* QSPI_SE */ \
//    4096,                   /* Sector erase is always 4KB */ \
//    0x06,                   /* QSPI_WREN */ \
//    0x04,                   /* QSPI_WRDI */ \
//    PROT_TYPE_SR,           /* Protection via SR */ \
//    {{0x3C,0x00},{0,0}},    /* QSPI_SP, QSPI_SU */ \
//    0x02,                   /* QSPI_PP */ \
//    0xEB,                   /* QSPI_READ_FAST */ \
//    1,                      /* 1 read dummy byte */ \
//    SECTOR_LAYOUT_REGULAR,  /* mad sectors */ \
//    {4096,{0,{0}}},         /* regular sector sizes */ \
//    0x05,                   /* QSPI_RDSR */ \
//    0x01,                   /* QSPI_WRSR */ \
//    0x01,                   /* QSPI_WIP_BIT_MASK */ \
//}

// DFU_FLASH_DEVICE is a comma-separated list of flash spec structures
// This define is used in sc_usb_audio/module_usb_audio/flashlib_user.c
//#define DFU_FLASH_DEVICE FL_QUADDEVICE_AT25FF321A

/* Calculate channel counts based on features */
#if (XUA_SPDIF_TX_EN)
#define SPDIF_TX_CHANS     (2)
#else
#define SPDIF_TX_CHANS     (0)
#endif

#if (XUA_SPDIF_RX_EN)
#define SPDIF_RX_CHANS     (2)
#else
#define SPDIF_RX_CHANS     (0)
#endif

#if (XUA_ADAT_TX_EN)
#define ADAT_TX_CHANS      (8)
#else
#define ADAT_TX_CHANS      (0)
#endif

#if (XUA_ADAT_RX_EN)
#define ADAT_RX_CHANS      (8)
#else
#define ADAT_RX_CHANS      (0)
#endif

/* Defines relating to channel count and channel arrangement (Set to 0 for disable) */
//:audio_defs
/* Number of USB streaming channels - by default calculate by counting audio interfaces */
#ifndef NUM_USB_CHAN_IN
#define NUM_USB_CHAN_IN    (I2S_CHANS_ADC + SPDIF_RX_CHANS + ADAT_RX_CHANS)         /* Device to Host */
#endif

#ifndef NUM_USB_CHAN_OUT
#define NUM_USB_CHAN_OUT   (I2S_CHANS_DAC + SPDIF_TX_CHANS + ADAT_TX_CHANS)         /* Host to Device */
#endif

/* Channel index of SPDIF Rx channels (duplicated DAC channels 1/2 when index is 0) */
/* If we have enough channels then tag on the end as separate channels, otherwise
 * duplicate channels 1/2 */
#if (NUM_USB_CHAN_OUT >= (I2S_CHANS_DAC+2))
#define SPDIF_TX_INDEX     (I2S_CHANS_DAC)
#else
#define SPDIF_TX_INDEX     (0)
#endif

/* Channel index of SPDIF Rx channels */
#if (NUM_USB_CHAN_IN >= (I2S_CHANS_ADC+2))
#define SPDIF_RX_INDEX     (I2S_CHANS_ADC)
#else
#define SPDIF_RX_INDEX     (0)
#endif

/* Channel index of ADAT Tx channels */
#if (XUA_SPDIF_TX_EN == 1)
#define ADAT_TX_INDEX      (SPDIF_TX_INDEX + 2)
#else
#define ADAT_TX_INDEX      (I2S_CHANS_DAC)
#endif

/* Channel index of ADAT Rx channels */
#if defined(XUA_SPDIF_RX_EN) && (XUA_SPDIF_RX_EN == 1)
#define ADAT_RX_INDEX      (SPDIF_RX_INDEX + 2)
#else
#define ADAT_RX_INDEX      (I2S_CHANS_ADC)
#endif

#endif
