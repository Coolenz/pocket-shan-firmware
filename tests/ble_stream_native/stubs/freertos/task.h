#include <test_platform.h>

TickType_t xTaskGetTickCount(void);
void vTaskDelayUntil(TickType_t *wake, TickType_t period);
void vTaskSuspend(TaskHandle_t task);
