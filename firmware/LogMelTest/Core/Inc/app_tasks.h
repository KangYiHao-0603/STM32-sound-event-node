#ifndef APP_TASKS_H
#define APP_TASKS_H

#include "main.h"
#include "FreeRTOS.h"
#include "task.h"
#include "queue.h"
#include "semphr.h"
#include "cmsis_os.h"

typedef struct {
    int      cls;      /* model_config.h 的類別編號 */
    float    score;
    uint32_t tick;
} SoundEvent;

extern QueueHandle_t alarmQueue;
extern QueueHandle_t netQueue;

/* 在 freertos.c 的 USER CODE BEGIN RTOS_QUEUES 呼叫:建立 queue / mutex。
   三個 task 由 CubeMX 的 Tasks and Queues 建立 (As external, Static) */
void App_TasksCreate(void);
void App_Log(const char *s);         /* 多個 task 共用 UART */

/* CubeMX task 的進入點 (Entry Function) */
void AlarmTask(void *arg);
void AITask(void *arg);
void WifiTask(void *arg);

/* CubeMX 在 freertos.c 產生的 handle (Task Name = aiTask) */
extern osThreadId_t aiTaskHandle;

#endif
