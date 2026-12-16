#pragma once
#include "FreeRTOS.h"
typedef void* TaskHandle_t;
BaseType_t xTaskCreate(void(*f)(void*),const char*n,uint32_t s,void*a,int p,TaskHandle_t*h);
void xTaskNotifyGive(TaskHandle_t);
uint32_t ulTaskNotifyTake(int,uint32_t);
