#include <test_platform.h>

typedef unsigned StaticQueue_t;
QueueHandle_t xQueueCreateStatic(unsigned capacity, size_t size, uint8_t *storage, StaticQueue_t *queue);
int xQueueSend(QueueHandle_t queue, const void *entry, TickType_t wait);
unsigned uxQueueMessagesWaiting(QueueHandle_t queue);
