#pragma once

typedef void (*TaskFunction_t)(void *);

int xTaskCreate(TaskFunction_t task, const char *name, unsigned stack_size,
                void *arg, int priority, void *handle);
void vTaskDelete(void *task);
