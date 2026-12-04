#include "canteen.h"

#include <string.h>

canteen_command_t canteen_parse(const uint8_t *text, size_t count, uint8_t *emotion)
{
    while (count && (text[count - 1] == '\r' || text[count - 1] == '\n' || text[count - 1] == '\0')) {
        --count;
    }
    if (count == 4 && memcmp(text, "WAIT", 4) == 0) {
        return CANTEEN_WAIT;
    }
    if (count == 6 && memcmp(text, "CANCEL", 6) == 0) {
        return CANTEEN_CANCEL;
    }
    if (count == 9 && memcmp(text, "EMOTION:", 8) == 0 && text[8] >= '0' && text[8] <= '3') {
        *emotion = text[8] - '0';
        return CANTEEN_EMOTION;
    }
    return CANTEEN_NONE;
}
