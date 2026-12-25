#ifndef APP_CONFIG_H
#define APP_CONFIG_H

/* ---- Wi-Fi / MQTT (ISM43362 只支援 2.4 GHz) ---- */
#define WIFI_SSID        "YOUR_WIFI_SSID"      /* 改成你的 Wi-Fi 名稱 */
#define WIFI_PASSWORD    "YOUR_WIFI_PASSWORD"  /* 改成你的 Wi-Fi 密碼 */
#define BROKER_IP         {172, 20, 10, 2}   /* 筆電的區網 IP,用 ipconfig 查 */
#define BROKER_PORT      1883
#define MQTT_CLIENT_ID   "stm32-sound-node"
#define TOPIC_EVENT      "iot/sound/event"
#define TOPIC_STATUS     "iot/sound/status"
/* 儀表板控制的燈:和 Node-RED 現有的「燈 A 開關」流程用同一組 topic */
#define TOPIC_LIGHT_SET   "home/light/set"     /* 儀表板 → 板子:on / off / toggle */
#define TOPIC_LIGHT_STATE "home/light/state"   /* 板子 → 儀表板:回報目前狀態 */

/* ---- 腳位 (CubeMX 都設成 GPIO_Output) ---- */
#define LED_ALARM_PORT   GPIOD
#define LED_ALARM_PIN    GPIO_PIN_14          /* Arduino D2 */
#define LED_STATUS_PORT  GPIOA
#define LED_STATUS_PIN   GPIO_PIN_3           /* Arduino D4 */
#define LED_LIGHT_PORT   GPIOB
#define LED_LIGHT_PIN    GPIO_PIN_4           /* Arduino D5,儀表板控制的燈 (CubeMX 已是 GPIO_Output) */
#define BUZZER_PORT      GPIOB
#define BUZZER_PIN       GPIO_PIN_0           /* Arduino D3 */

/* 0: 有源蜂鳴器   1: 無源蜂鳴器 (PB0 改成 TIM3_CH3 PWM) */
#define BUZZER_PASSIVE     0
/* 低電位觸發的模組改成 1 (僅有源) */
#define BUZZER_ACTIVE_LOW  1

#endif
