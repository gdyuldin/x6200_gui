#include "hkey_map.h"

hkey_t port_hkey_decode(uint32_t raw) {
    switch (raw) {
        case 0x04:
            return HKEY_DOWN;

        case 0x11:
            return HKEY_BAND_DOWN;
        case 0x12:
            return HKEY_BAND_UP;
        case 0x13:
            return HKEY_F3;
        case 0x14:
            return HKEY_VOL_UP;
        case 0x15:
            return HKEY_VOL_DOWN;
        case 0x16:
            return HKEY_AB;
        case 0x17:
            return HKEY_0;
        case 0x18:
            return HKEY_3;
        case 0x19:
            return HKEY_4;
        case 0x1A:
            return HKEY_5;
        case 0x1B:
            return HKEY_6;
        case 0x1C:
            return HKEY_7;
        case 0x1D:
            return HKEY_8;
        case 0x1E:
            return HKEY_9;
        case 0x1F:
            return HKEY_DOT;

        case 0x24:
            return HKEY_HOME;
        case 0x28:
            return HKEY_FINP;

        case 0x44:
            return HKEY_F2;
        case 0x48:
            return HKEY_F1;

        case 0x81:
            return HKEY_VM;
        case 0x84:
            return HKEY_UP;

        case 0xE1:
            return HKEY_1;
        case 0xE2:
            return HKEY_2;
        case 0xE8:
            return HKEY_MODE;

        default:
            return HKEY_UNKNOWN;
    }
}
