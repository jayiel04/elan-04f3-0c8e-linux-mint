/*
 * Driver personalizado para lectores de huella ELAN Match-On-Chip 2 (ARM-M4)
 * Optimizado y corregido para HP Laptop 15-fc0xxx (USB ID 04f3:0c8e) en Linux Mint.
 *
 * Basado en el trabajo original de ingeniería inversa de Davide Depau:
 * Copyright (C) 2021-2023 Davide Depau <davide@depau.eu>
 * Con correcciones de protocolo 04f3:0c8e, soporte multidedo, borrado selectivo
 * y seguridad de memoria GTask/GError para libfprint 1.94.7+tod1.
 *
 * Licencia: GNU Lesser General Public License v2.1+ (LGPL-2.1-or-later)
 */

#pragma once

#include <stdbool.h>
#include <libusb.h>

#include "fpi-device.h"
#include "fpi-ssm.h"

#define ELANMOC2_DRIVER_FULLNAME "ELAN Match-on-Chip 2"
#define ELANMOC2_VEND_ID 0x04f3

#define ELANMOC2_ENROLL_TIMES 8
#define ELANMOC2_CMD_MAX_LEN 4
#define ELANMOC2_MAX_PRINTS 10
#define ELANMOC2_MAX_RETRIES 5
#define ELANMOC2_RETRY_DELAY_MS 100
#define ELANMOC2_FINGER_INFO_RETRIES 4
#define ELANMOC2_FINGER_INFO_DELAY_MS 60
#define ELANMOC2_WIPE_WAIT_MS 5000

/* Parámetros de endpoints USB Bulk */
#define ELANMOC2_EP_CMD_OUT (0x1 | FPI_USB_ENDPOINT_OUT)
#define ELANMOC2_EP_CMD_IN (0x3 | FPI_USB_ENDPOINT_IN)
#define ELANMOC2_EP_MOC_CMD_IN (0x4 | FPI_USB_ENDPOINT_IN)
#define ELANMOC2_USB_SEND_TIMEOUT 10000
#define ELANMOC2_USB_RECV_TIMEOUT 10000
#define ELANMOC2_USB_CANCEL_TIMEOUT 500
/* IMPORTANTE: En 04f3:0c8e, cmd_finger_info (40 ff 12) devuelve 70 bytes
 * (64 + 6 bytes en dos paquetes USB Bulk). Leer solo 64 bytes deja 6 bytes
 * residuales (00 00 00 00 00 00) en la FIFO de EP 0x83 y desincroniza todo
 * comando posterior. Usamos 128 bytes (2 * wMaxPacketSize) en Bulk IN. */
#define ELANMOC2_USB_RX_BUF_SIZE 128
#define ELANMOC2_MAX_STRAY_PACKETS 8

/* Códigos de respuesta del sensor */
#define ELANMOC2_RESP_MOVE_DOWN 0x41
#define ELANMOC2_RESP_MOVE_RIGHT 0x42
#define ELANMOC2_RESP_MOVE_UP 0x43
#define ELANMOC2_RESP_MOVE_LEFT 0x44
#define ELANMOC2_RESP_MAX_ENROLLED_REACHED 0xdd
#define ELANMOC2_RESP_SENSOR_DIRTY 0xfb
#define ELANMOC2_RESP_NOT_ENROLLED 0xfd
#define ELANMOC2_RESP_NOT_ENOUGH_SURFACE 0xfe
#define ELANMOC2_RESP_BUSY_OR_RETRY 0xff

/* Banderas de dispositivo y quirks específicos por firmware */
#define ELANMOC2_ALL_DEV 0
#define ELANMOC2_DEV_0C5E (1 << 0)
/* Firmware 04f3:0c8e requiere comando IDENTIFY de 4 bytes (40 ff 03 00) */
#define ELANMOC2_QUIRK_IDENTIFY_4B (1 << 1)
/* Firmware 04f3:0c8e no soporta check_enroll_collision (40 ff 10) tras enrolar */
#define ELANMOC2_QUIRK_SKIP_LATE_REENROLL (1 << 2)
/* Firmware 04f3:0c8e puede devolver 0x03 además de 0x00 al completar etapa */
#define ELANMOC2_QUIRK_ENROLL_CODE3_OK (1 << 3)
/* Nunca borrar todo el sensor como fallback silencioso si falla borrar 1 huella */
#define ELANMOC2_QUIRK_NO_WIPE_FALLBACK (1 << 4)

/* En 04f3:0c8e comprobado en vivo:
 * - Requiere IDENTIFY de 4 bytes (40 ff 03 00)
 * - Soporta check_enroll_collision (40 ff 10 -> responde 40 00 ff) y el firmware
 *   lo requiere antes de COMMIT (40 ff 11) cuando ya existen huellas en flash. */
#define ELANMOC2_DEV_0C8E (ELANMOC2_QUIRK_IDENTIFY_4B | \
                           ELANMOC2_QUIRK_ENROLL_CODE3_OK | \
                           ELANMOC2_QUIRK_NO_WIPE_FALLBACK)

/* Longitud máxima del user_id en la respuesta de 70 bytes de finger_info */
#define ELANMOC2_FINGER_INFO_LEN 70
#define ELANMOC2_USER_ID_MAX_LEN 62
#define ELANMOC2_USER_ID_MAX_LEN_0C5E 61

G_DECLARE_FINAL_TYPE (FpiDeviceElanMoC2, fpi_device_elanmoc2, FPI, DEVICE_ELANMOC2, FpDevice)

typedef struct elanmoc2_cmd
{
  unsigned char cmd[ELANMOC2_CMD_MAX_LEN];
  guint8        cmd_header_len;
  int           out_len;
  int           min_in_len;
  int           max_in_len;
  int           ep_in;
  unsigned int  devices;
  gboolean      is_cancellable;
} Elanmoc2Cmd;

/* Comandos cancelables (esperan colocación física del dedo en EP 0x84) */

static const Elanmoc2Cmd cmd_identify = {
  .cmd = {0xff, 0x03},
  .cmd_header_len = 2,
  .out_len = 3,
  .min_in_len = 2,
  .max_in_len = 64,
  .ep_in = ELANMOC2_EP_MOC_CMD_IN,
  .is_cancellable = TRUE,
};

static const Elanmoc2Cmd cmd_enroll = {
  .cmd = {0xff, 0x01},
  .cmd_header_len = 2,
  .out_len = 7,
  .min_in_len = 2,
  .max_in_len = 64,
  .ep_in = ELANMOC2_EP_MOC_CMD_IN,
  .is_cancellable = TRUE,
};

/* Comandos rápidos de control / almacenamiento (responden en EP 0x83) */

static const Elanmoc2Cmd cmd_get_fw_ver = {
  .cmd = {0x19},
  .cmd_header_len = 1,
  .out_len = 2,
  .min_in_len = 2,
  .max_in_len = 64,
  .ep_in = ELANMOC2_EP_CMD_IN,
};

static const Elanmoc2Cmd cmd_finger_info = {
  .cmd = {0xff, 0x12},
  .cmd_header_len = 2,
  .out_len = 4,
  .min_in_len = 2,
  .max_in_len = 64,
  .ep_in = ELANMOC2_EP_CMD_IN,
};

static const Elanmoc2Cmd cmd_get_enrolled_count = {
  .cmd = {0xff, 0x04},
  .cmd_header_len = 2,
  .out_len = 3,
  .min_in_len = 2,
  .max_in_len = 64,
  .ep_in = ELANMOC2_EP_CMD_IN,
};

static const Elanmoc2Cmd cmd_abort = {
  .cmd = {0xff, 0x02},
  .cmd_header_len = 2,
  .out_len = 3,
  .min_in_len = 2,
  .max_in_len = 64,
  .ep_in = ELANMOC2_EP_CMD_IN,
};

static const Elanmoc2Cmd cmd_commit = {
  .cmd = {0xff, 0x11},
  .cmd_header_len = 2,
  .out_len = 72,
  .min_in_len = 2,
  .max_in_len = 64, /* 04f3:0c8e devuelve 3 bytes (40 00 ff) */
  .ep_in = ELANMOC2_EP_CMD_IN,
};

static const Elanmoc2Cmd cmd_check_enroll_collision = {
  .cmd = {0xff, 0x10},
  .cmd_header_len = 2,
  .out_len = 3,
  .min_in_len = 2,
  .max_in_len = 64,
  .ep_in = ELANMOC2_EP_CMD_IN,
};

static const Elanmoc2Cmd cmd_delete = {
  .cmd = {0xff, 0x13},
  .cmd_header_len = 2,
  .out_len = 72,
  .min_in_len = 2,
  .max_in_len = 64,
  .ep_in = ELANMOC2_EP_CMD_IN,
};

static const Elanmoc2Cmd cmd_wipe_sensor = {
  .cmd = {0xff, 0x99},
  .cmd_header_len = 2,
  .out_len = 3,
  .min_in_len = 0,
  .max_in_len = 0,
  .ep_in = ELANMOC2_EP_CMD_IN,
};

enum IdentifyStates {
  IDENTIFY_GET_NUM_ENROLLED,
  IDENTIFY_CHECK_NUM_ENROLLED,
  IDENTIFY_IDENTIFY,
  IDENTIFY_GET_FINGER_INFO,
  IDENTIFY_SEND_FINGER_INFO,
  IDENTIFY_CHECK_FINGER_INFO,
  IDENTIFY_NUM_STATES
};

enum ListStates {
  LIST_GET_NUM_ENROLLED,
  LIST_CHECK_NUM_ENROLLED,
  LIST_GET_FINGER_INFO,
  LIST_CHECK_FINGER_INFO,
  LIST_NUM_STATES
};

enum EnrollStates {
  ENROLL_GET_NUM_ENROLLED,
  ENROLL_CHECK_NUM_ENROLLED,
  ENROLL_FIND_FREE_SLOT,
  ENROLL_CHECK_FREE_SLOT,
  ENROLL_EARLY_REENROLL_CHECK,
  ENROLL_GET_ENROLLED_FINGER_INFO,
  ENROLL_ATTEMPT_DELETE,
  ENROLL_CHECK_DELETED,
  ENROLL_WIPE_SENSOR,
  ENROLL_ENROLL,
  ENROLL_CHECK_ENROLLED,
  ENROLL_LATE_REENROLL_CHECK,
  ENROLL_COMMIT,
  ENROLL_CHECK_COMMITTED,
  ENROLL_NUM_STATES
};

enum DeleteStates {
  DELETE_GET_NUM_ENROLLED,
  DELETE_DELETE,
  DELETE_CHECK_DELETED,
  DELETE_NUM_STATES
};

enum ClearStorageStates {
  CLEAR_STORAGE_WIPE_SENSOR,
  CLEAR_STORAGE_WAIT_SENSOR,
  CLEAR_STORAGE_GET_NUM_ENROLLED,
  CLEAR_STORAGE_CHECK_NUM_ENROLLED,
  CLEAR_STORAGE_NUM_STATES
};
