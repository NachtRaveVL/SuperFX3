#pragma once
#include <cstring>
#define PICO_UNIQUE_BOARD_ID_SIZE_BYTES 8
inline void pico_get_unique_board_id_string(char* id, unsigned len) {
    const char serial[] = "0123456789ABCDEF";
    if (len >= sizeof(serial))
        std::memcpy(id, serial, sizeof(serial));
}
