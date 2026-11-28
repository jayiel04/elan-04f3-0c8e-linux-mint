/*
 * Driver personalizado para lectores de huella ELAN Match-On-Chip 2 (ARM-M4)
 * Optimizado y corregido para HP Laptop 15-fc0xxx (USB ID 04f3:0c8e) en Linux Mint.
 *
 * Basado en el trabajo original de ingeniería inversa de Davide Depau:
 * Copyright (C) 2021-2023 Davide Depau <davide@depau.eu>
 *
 * Mejoras y correcciones incorporadas para 04f3:0c8e:
 * 1. Comando IDENTIFY de 4 bytes (40 ff 03 00) requerido por el firmware 0c8e.
 * 2. Lecturas USB Bulk de paquete completo (64 bytes) para aceptar respuestas
 *    variables del firmware 0c8e (p. ej. 3 bytes `40 00 ff` en COMMIT) y
 *    descartar paquetes nulos espurios al abrir el sensor.
 * 3. Reintento automático en `cmd_finger_info` cuando el chip responde primero
 *    con un ACK corto de 2 bytes (`40 00`) antes de entregar los 64 bytes del ID.
 * 4. Soporte multidedo real (hasta 10 huellas en el chip) sin borrar todo el
 *    almacenamiento en cada enrolamiento, más soporte completo de `list`,
 *    `delete` individual (para Fingwit / fprintd-delete) y `clear_storage`.
 * 5. Corrección de todos los errores de doble liberación (GError / GTask) y
 *    carreras de cancelación al cerrar el dispositivo.
 *
 * Licencia: GNU Lesser General Public License v2.1+ (LGPL-2.1-or-later)
 */

#define FP_COMPONENT "elanmoc2"

#include <glib.h>
#include <string.h>
#include <sys/param.h>

#include "drivers_api.h"
#include "elanmoc2.h"

struct _FpiDeviceElanMoC2
{
  FpDevice parent;

  /* Propiedades del modelo */
  unsigned int dev_type;
  guint16      fw_ver;

  /* Estado de transferencia USB asíncrona */
  GBytes            *buffer_in;
  const Elanmoc2Cmd *in_flight_cmd;
  const Elanmoc2Cmd *rx_cmd;
  gboolean           rx_short_is_error;
  guint              rx_discarded;

  /* Estado de máquina de estados (SSM) */
  FpiSsm      *ssm;
  unsigned int enrolled_num;
  unsigned int enrolled_num_retries;
  unsigned int finger_info_retries;
  unsigned int print_index;
  GPtrArray   *list_result;

  /* Estado de enrolamiento */
  int          enroll_stage;
  int          enroll_times;
  unsigned int scan_slot;
  unsigned int target_slot;
  FpPrint     *enroll_print;
};

G_DEFINE_TYPE (FpiDeviceElanMoC2, fpi_device_elanmoc2, FP_TYPE_DEVICE);

static void elanmoc2_cmd_usb_callback (FpiUsbTransfer *transfer,
                                       FpDevice       *device,
                                       gpointer        user_data,
                                       GError         *error);

static int
elanmoc2_cmd_out_len (FpiDeviceElanMoC2 *self, const Elanmoc2Cmd *cmd)
{
  if (cmd == &cmd_identify && (self->dev_type & ELANMOC2_QUIRK_IDENTIFY_4B))
    return 4;

  return cmd->out_len;
}

static void
elanmoc2_cmd_receive (FpDevice *device)
{
  FpiDeviceElanMoC2 *self = FPI_DEVICE_ELANMOC2 (device);
  const Elanmoc2Cmd *cmd = self->rx_cmd;
  FpiUsbTransfer *transfer_in = fpi_usb_transfer_new (device);

  transfer_in->short_is_error = FALSE;

  fpi_usb_transfer_fill_bulk (transfer_in,
                              cmd->ep_in,
                              MAX (cmd->max_in_len, ELANMOC2_USB_RX_BUF_SIZE));

  /* Los comandos que esperan el dedo no expiran por timeout interno USB;
   * finalizan cuando el usuario apoya el dedo o PAM/fprintd cancela. */
  fpi_usb_transfer_submit (transfer_in,
                           cmd->is_cancellable ? 0 : ELANMOC2_USB_RECV_TIMEOUT,
                           cmd->is_cancellable ? fpi_device_get_cancellable (device) : NULL,
                           elanmoc2_cmd_usb_callback,
                           NULL);
}

static void
elanmoc2_cmd_usb_callback (FpiUsbTransfer *transfer,
                           FpDevice       *device,
                           gpointer        user_data,
                           GError         *error)
{
  FpiDeviceElanMoC2 *self = FPI_DEVICE_ELANMOC2 (device);
  const gboolean short_is_error = GPOINTER_TO_INT (user_data);

  if (self->ssm == NULL)
    {
      self->in_flight_cmd = NULL;
      self->rx_cmd = NULL;
      if (error)
        {
          fp_dbg ("USB callback after SSM completion: %s", error->message);
          g_error_free (error);
        }
      return;
    }

  if (error)
    {
      self->in_flight_cmd = NULL;
      self->rx_cmd = NULL;
      fpi_ssm_mark_failed (g_steal_pointer (&self->ssm),
                           g_steal_pointer (&error));
      return;
    }

  if (self->in_flight_cmd != NULL)
    {
      /* Fase de envío completada */
      const Elanmoc2Cmd *cmd = g_steal_pointer (&self->in_flight_cmd);

      if (cmd->min_in_len == 0)
        {
          fpi_ssm_next_state (self->ssm);
          return;
        }

      self->rx_cmd = cmd;
      self->rx_short_is_error = short_is_error;
      self->rx_discarded = 0;
      elanmoc2_cmd_receive (device);
      return;
    }

  /* Fase de recepción completada */
  const Elanmoc2Cmd *cmd = self->rx_cmd;

  /* Descartar tramas nulas espurias (p. ej. 6 bytes en 0x00 en sensores ARM-M4) */
  if (cmd != NULL && transfer->actual_length > 0 && transfer->buffer[0] == 0x00)
    {
      fp_warn ("Descartando paquete nulo espurio de %" G_GSSIZE_FORMAT " bytes en EP 0x%02x",
               transfer->actual_length, cmd->ep_in);

      if (cmd == &cmd_get_enrolled_count)
        {
          self->rx_cmd = NULL;
          g_clear_pointer (&self->buffer_in, g_bytes_unref);
          self->buffer_in = g_bytes_new (NULL, 0);
          fpi_ssm_next_state (self->ssm);
          return;
        }

      if (++self->rx_discarded <= ELANMOC2_MAX_STRAY_PACKETS)
        {
          elanmoc2_cmd_receive (device);
          return;
        }

      self->rx_cmd = NULL;
      fpi_ssm_mark_failed (g_steal_pointer (&self->ssm),
                           fpi_device_error_new_msg (FP_DEVICE_ERROR_PROTO,
                                                     "Demasiados paquetes nulos del sensor"));
      return;
    }

  self->rx_cmd = NULL;

  if (cmd != NULL && self->rx_short_is_error &&
      transfer->actual_length < cmd->min_in_len)
    {
      fpi_ssm_mark_failed (g_steal_pointer (&self->ssm),
                           fpi_device_error_new_msg (FP_DEVICE_ERROR_PROTO,
                                                     "Respuesta demasiado corta del sensor"));
      return;
    }

  if (transfer->actual_length > 0 && transfer->buffer[0] != 0x40)
    {
      fpi_ssm_mark_failed (g_steal_pointer (&self->ssm),
                           fpi_device_error_new_msg (FP_DEVICE_ERROR_PROTO,
                                                     "Cabecera de respuesta inválida del sensor"));
      return;
    }

  g_clear_pointer (&self->buffer_in, g_bytes_unref);
  self->buffer_in = g_bytes_new_take (g_steal_pointer (&transfer->buffer),
                                      transfer->actual_length);
  fpi_ssm_next_state (self->ssm);
}

static void
elanmoc2_cmd_transceive_full (FpDevice          *device,
                              const Elanmoc2Cmd *cmd,
                              GByteArray        *buffer_out,
                              gboolean           short_is_error)
{
  FpiDeviceElanMoC2 *self = FPI_DEVICE_ELANMOC2 (device);
  const int expected_len = elanmoc2_cmd_out_len (self, cmd);

  g_assert (buffer_out->len == (guint) expected_len);

  if (self->in_flight_cmd != NULL)
    {
      fp_warn ("Comando previo aún en vuelo; ignorando envío duplicado");
      return;
    }

  self->in_flight_cmd = cmd;

  g_autoptr(FpiUsbTransfer) transfer_out = fpi_usb_transfer_new (device);
  transfer_out->short_is_error = TRUE;
  fpi_usb_transfer_fill_bulk_full (transfer_out,
                                   ELANMOC2_EP_CMD_OUT,
                                   g_byte_array_steal (buffer_out, NULL),
                                   expected_len,
                                   g_free);

  fpi_usb_transfer_submit (g_steal_pointer (&transfer_out),
                           ELANMOC2_USB_SEND_TIMEOUT,
                           cmd->is_cancellable ? fpi_device_get_cancellable (device) : NULL,
                           elanmoc2_cmd_usb_callback,
                           GINT_TO_POINTER (short_is_error));
}

static void
elanmoc2_cmd_transceive (FpDevice          *device,
                         const Elanmoc2Cmd *cmd,
                         GByteArray        *buffer_out)
{
  elanmoc2_cmd_transceive_full (device, cmd, buffer_out, TRUE);
}

static GByteArray *
elanmoc2_prepare_cmd (FpiDeviceElanMoC2 *self, const Elanmoc2Cmd *cmd)
{
  if (cmd->devices != ELANMOC2_ALL_DEV && !(cmd->devices & self->dev_type))
    return NULL;

  const int out_len = elanmoc2_cmd_out_len (self, cmd);
  g_assert (out_len > 0);

  GByteArray *buffer = g_byte_array_new ();
  g_byte_array_set_size (buffer, out_len);
  memset (buffer->data, 0, buffer->len);

  buffer->data[0] = 0x40;
  memcpy (&buffer->data[1], cmd->cmd, cmd->cmd_header_len);

  /* En 04f3:0c8e, buffer->data[3] queda inicializado a 0x00 (40 ff 03 00) */
  return buffer;
}

static void
elanmoc2_print_set_data (FpPrint      *print,
                         guchar        finger_id,
                         guchar        user_id_len,
                         const guchar *user_id)
{
  fpi_print_set_type (print, FPI_PRINT_RAW);
  fpi_print_set_device_stored (print, TRUE);

  GVariant *user_id_v = g_variant_new_fixed_array (G_VARIANT_TYPE_BYTE,
                                                   user_id,
                                                   user_id_len,
                                                   sizeof (guchar));
  GVariant *fpi_data = g_variant_new ("(y@ay)", finger_id, user_id_v);
  g_object_set (print, "fpi-data", fpi_data, NULL);
}

static void
elanmoc2_print_get_data (FpPrint       *print,
                         guchar        *finger_id,
                         guchar        *user_id_len,
                         guchar       **user_id)
{
  g_autoptr(GVariant) fpi_data = NULL;
  g_autoptr(GVariant) user_id_v = NULL;

  g_object_get (print, "fpi-data", &fpi_data, NULL);
  g_assert_nonnull (fpi_data);

  g_variant_get (fpi_data, "(y@ay)", finger_id, &user_id_v);
  g_assert_nonnull (user_id_v);

  gsize user_id_len_s = 0;
  gconstpointer user_id_tmp = g_variant_get_fixed_array (user_id_v,
                                                         &user_id_len_s,
                                                         sizeof (guchar));
  g_assert (user_id_len_s <= 255);

  *user_id_len = (guchar) user_id_len_s;
  *user_id = g_memdup2 (user_id_tmp, user_id_len_s);
}

static FpPrint *
elanmoc2_print_new_with_user_id (FpiDeviceElanMoC2 *self,
                                 guchar             finger_id,
                                 guchar             user_id_len,
                                 const guchar      *user_id)
{
  FpPrint *print = fp_print_new (FP_DEVICE (self));

  elanmoc2_print_set_data (print, finger_id, user_id_len, user_id);
  return g_steal_pointer (&print);
}

static guint
elanmoc2_get_user_id_offset (FpiDeviceElanMoC2 *self)
{
  return (self->dev_type & ELANMOC2_DEV_0C5E) ? 3 : 2;
}

static guint
elanmoc2_get_user_id_max_length (FpiDeviceElanMoC2 *self)
{
  return (self->dev_type & ELANMOC2_DEV_0C5E) ?
         ELANMOC2_USER_ID_MAX_LEN_0C5E :
         ELANMOC2_USER_ID_MAX_LEN;
}

static GBytes *
elanmoc2_get_user_id_string (FpiDeviceElanMoC2 *self,
                             GBytes            *finger_info_response)
{
  gsize resp_size = g_bytes_get_size (finger_info_response);
  guint offset = elanmoc2_get_user_id_offset (self);

  if (resp_size <= offset)
    return g_bytes_new_static ("", 0);

  guint max_len = MIN (elanmoc2_get_user_id_max_length (self),
                       (guint) (resp_size - offset));

  const guint8 *data = g_bytes_get_data (finger_info_response, NULL);
  gchar *buf = g_malloc0 (max_len + 1);
  memcpy (buf, &data[offset], max_len);
  buf[max_len] = '\0';

  return g_bytes_new_take (buf, max_len);
}

static gboolean
elanmoc2_finger_info_is_present (FpiDeviceElanMoC2 *self,
                                 GBytes            *finger_info_response)
{
  gsize resp_size = g_bytes_get_size (finger_info_response);
  guint offset = elanmoc2_get_user_id_offset (self);

  if (resp_size < offset + 4)
    return FALSE;

  const guint8 *data = g_bytes_get_data (finger_info_response, NULL);
  return memcmp (&data[offset], "FP1-", 4) == 0;
}

static FpPrint *
elanmoc2_print_new_from_finger_info (FpiDeviceElanMoC2 *self,
                                     guint8             finger_id,
                                     GBytes            *finger_info_resp)
{
  g_autoptr(GBytes) user_id = elanmoc2_get_user_id_string (self, finger_info_resp);
  gsize raw_len = g_bytes_get_size (user_id);
  const gchar *user_id_data = g_bytes_get_data (user_id, NULL);
  guint8 user_id_len = (guint8) raw_len;

  if (user_id_data != NULL && g_str_has_prefix (user_id_data, "FP"))
    {
      user_id_len = (guint8) strnlen (user_id_data, raw_len);
      fp_info ("Plantilla leída del slot %u: %s", finger_id, user_id_data);
    }
  else
    {
      fp_info ("Plantilla en slot %u sin prefijo libfprint (%u bytes)",
               finger_id, user_id_len);
    }

  FpPrint *print = elanmoc2_print_new_with_user_id (self,
                                                    finger_id,
                                                    user_id_len,
                                                    (const guchar *) user_id_data);

  if (user_id_data == NULL || !fpi_print_fill_from_user_id (print, user_id_data))
    fp_info ("El slot %u no fue creado por libfprint", finger_id);

  return g_steal_pointer (&print);
}

static void
elanmoc2_abort_sync (FpDevice *device)
{
  FpiDeviceElanMoC2 *self = FPI_DEVICE_ELANMOC2 (device);
  g_autoptr(GError) error = NULL;
  g_autoptr(GByteArray) buffer_out = elanmoc2_prepare_cmd (self, &cmd_abort);

  if (buffer_out == NULL)
    return;

  guint out_len = buffer_out->len;
  g_autoptr(FpiUsbTransfer) transfer_out = fpi_usb_transfer_new (device);
  transfer_out->short_is_error = TRUE;
  fpi_usb_transfer_fill_bulk_full (transfer_out,
                                   ELANMOC2_EP_CMD_OUT,
                                   g_byte_array_steal (buffer_out, NULL),
                                   out_len,
                                   g_free);

  if (!fpi_usb_transfer_submit_sync (transfer_out, ELANMOC2_USB_CANCEL_TIMEOUT, &error))
    {
      fp_dbg ("Abort send ignorado: %s", error->message);
      return;
    }

  /* Drenar el ACK de 2 bytes en EP 0x83 para no desincronizar el siguiente comando */
  g_autoptr(FpiUsbTransfer) transfer_in = fpi_usb_transfer_new (device);
  transfer_in->short_is_error = FALSE;
  fpi_usb_transfer_fill_bulk (transfer_in, ELANMOC2_EP_CMD_IN, ELANMOC2_USB_RX_BUF_SIZE);
  fpi_usb_transfer_submit_sync (transfer_in, ELANMOC2_USB_CANCEL_TIMEOUT, NULL);
}

static void
elanmoc2_cancel (FpDevice *device)
{
  fp_info ("Cancelando espera de dedo en sensor ELAN MoC2");
  elanmoc2_abort_sync (device);
}

static void
elanmoc2_open (FpDevice *device)
{
  g_autoptr(GError) error = NULL;
  FpiDeviceElanMoC2 *self = FPI_DEVICE_ELANMOC2 (device);

  if (!g_usb_device_reset (fpi_device_get_usb_device (device), &error))
    {
      fpi_device_open_complete (device, g_steal_pointer (&error));
      return;
    }

  if (!g_usb_device_claim_interface (fpi_device_get_usb_device (device), 0, 0, &error))
    {
      fpi_device_open_complete (device, g_steal_pointer (&error));
      return;
    }

  self->dev_type = fpi_device_get_driver_data (device);
  self->enroll_times = ELANMOC2_ENROLL_TIMES;
  self->in_flight_cmd = NULL;
  self->rx_cmd = NULL;
  g_clear_pointer (&self->buffer_in, g_bytes_unref);

  fpi_device_set_nr_enroll_stages (device, self->enroll_times);
  fpi_device_open_complete (device, NULL);
}

static void
elanmoc2_close (FpDevice *device)
{
  g_autoptr(GError) error = NULL;
  FpiDeviceElanMoC2 *self = FPI_DEVICE_ELANMOC2 (device);

  fp_info ("Cerrando dispositivo ELAN MoC2");
  self->in_flight_cmd = NULL;
  self->rx_cmd = NULL;
  g_clear_pointer (&self->buffer_in, g_bytes_unref);

  /* No enviar cmd_abort en reposo al cerrar: si había una espera activa ya se
   * ejecutó elanmoc2_cancel(), y enviar abort extra puede bloquear firmwares ARM-M4. */
  g_usb_device_release_interface (fpi_device_get_usb_device (device), 0, 0, &error);
  fpi_device_close_complete (device, g_steal_pointer (&error));
}

static void
elanmoc2_ssm_completed_callback (FpiSsm *ssm, FpDevice *device, GError *error)
{
  if (error)
    fpi_device_action_error (device, error);
}

static void
elanmoc2_perform_get_num_enrolled (FpiDeviceElanMoC2 *self, FpiSsm *ssm)
{
  self->enrolled_num_retries++;
  g_autoptr(GByteArray) buffer_out = elanmoc2_prepare_cmd (self, &cmd_get_enrolled_count);

  if (buffer_out == NULL)
    {
      fpi_ssm_next_state (ssm);
      return;
    }

  elanmoc2_cmd_transceive_full (FP_DEVICE (self),
                                &cmd_get_enrolled_count,
                                buffer_out,
                                FALSE);
}

static GError *
elanmoc2_get_num_enrolled_retry_or_error (FpiDeviceElanMoC2 *self,
                                          FpiSsm            *ssm,
                                          int                retry_state)
{
  if (self->enrolled_num_retries >= ELANMOC2_MAX_RETRIES)
    return fpi_device_error_new_msg (FP_DEVICE_ERROR_GENERAL,
                                     "El sensor no respondió al conteo de huellas");

  fpi_ssm_jump_to_state_delayed (ssm, retry_state, ELANMOC2_RETRY_DELAY_MS);
  return NULL;
}

static GError *
elanmoc2_get_finger_error (FpiDeviceElanMoC2 *self,
                           GBytes            *buffer_in,
                           gboolean          *out_can_retry)
{
  g_assert_nonnull (buffer_in);
  gsize len = g_bytes_get_size (buffer_in);
  if (len < 2)
    {
      *out_can_retry = FALSE;
      return fpi_device_error_new_msg (FP_DEVICE_ERROR_PROTO,
                                       "Respuesta de dedo incompleta");
    }

  const guint8 *data_in = g_bytes_get_data (buffer_in, NULL);

  /* Los índices válidos de slot (0x00..0x09) tienen el nibble alto en 0 */
  if ((data_in[1] & 0xF0) == 0)
    {
      *out_can_retry = TRUE;
      return NULL;
    }

  switch ((unsigned char) data_in[1])
    {
    case ELANMOC2_RESP_MOVE_DOWN:
      *out_can_retry = TRUE;
      return fpi_device_retry_new_msg (FP_DEVICE_RETRY_CENTER_FINGER,
                                       "Mueve el dedo ligeramente hacia abajo");

    case ELANMOC2_RESP_MOVE_RIGHT:
      *out_can_retry = TRUE;
      return fpi_device_retry_new_msg (FP_DEVICE_RETRY_CENTER_FINGER,
                                       "Mueve el dedo ligeramente a la derecha");

    case ELANMOC2_RESP_MOVE_UP:
      *out_can_retry = TRUE;
      return fpi_device_retry_new_msg (FP_DEVICE_RETRY_CENTER_FINGER,
                                       "Mueve el dedo ligeramente hacia arriba");

    case ELANMOC2_RESP_MOVE_LEFT:
      *out_can_retry = TRUE;
      return fpi_device_retry_new_msg (FP_DEVICE_RETRY_CENTER_FINGER,
                                       "Mueve el dedo ligeramente a la izquierda");

    case ELANMOC2_RESP_SENSOR_DIRTY:
      *out_can_retry = TRUE;
      return fpi_device_retry_new_msg (FP_DEVICE_RETRY_REMOVE_FINGER,
                                       "El sensor está húmedo o sucio; límpialo e intenta de nuevo");

    case ELANMOC2_RESP_NOT_ENOUGH_SURFACE:
      *out_can_retry = TRUE;
      return fpi_device_retry_new_msg (FP_DEVICE_RETRY_REMOVE_FINGER,
                                       "Apoya mejor la yema del dedo sobre el lector");

    case ELANMOC2_RESP_BUSY_OR_RETRY:
      *out_can_retry = TRUE;
      return fpi_device_retry_new_msg (FP_DEVICE_RETRY_CENTER_FINGER,
                                       "Vuelve a colocar el dedo sobre el lector");

    case ELANMOC2_RESP_NOT_ENROLLED:
      *out_can_retry = FALSE;
      return fpi_device_error_new_msg (FP_DEVICE_ERROR_DATA_NOT_FOUND,
                                       "Huella no reconocida");

    case ELANMOC2_RESP_MAX_ENROLLED_REACHED:
      *out_can_retry = FALSE;
      return fpi_device_error_new_msg (FP_DEVICE_ERROR_DATA_FULL,
                                       "Memoria del lector llena (máximo 10 huellas)");

    default:
      *out_can_retry = FALSE;
      return fpi_device_error_new_msg (FP_DEVICE_ERROR_GENERAL,
                                       "Código de error desconocido del sensor: 0x%02x",
                                       data_in[1]);
    }
}

static void
elanmoc2_identify_verify_complete (FpDevice *device, GError *error)
{
  if (fpi_device_get_current_action (device) == FPI_DEVICE_ACTION_IDENTIFY)
    fpi_device_identify_complete (device, error);
  else
    fpi_device_verify_complete (device, error);
}

static void
elanmoc2_identify_verify_report_print (FpDevice *device, FpPrint *print)
{
  g_autoptr(FpPrint) owned_print = print;

  if (fpi_device_get_current_action (device) == FPI_DEVICE_ACTION_IDENTIFY)
    {
      if (owned_print != NULL)
        {
          GPtrArray *gallery = NULL;
          fpi_device_get_identify_data (device, &gallery);

          for (guint i = 0; gallery != NULL && i < gallery->len; i++)
            {
              FpPrint *to_match = g_ptr_array_index (gallery, i);
              if (fp_print_equal (to_match, owned_print))
                {
                  fp_info ("Identify exitoso en galería (índice %u)", i);
                  fpi_device_identify_report (device,
                                              to_match,
                                              g_steal_pointer (&owned_print),
                                              NULL);
                  return;
                }
            }
          fp_info ("Huella en chip no coincide con la galería del usuario actual");
        }
      fpi_device_identify_report (device, NULL, g_steal_pointer (&owned_print), NULL);
    }
  else
    {
      FpiMatchResult result = FPI_MATCH_FAIL;
      if (owned_print != NULL)
        {
          FpPrint *to_match = NULL;
          fpi_device_get_verify_data (device, &to_match);
          g_assert_nonnull (to_match);

          if (fp_print_equal (to_match, owned_print))
            {
              fp_info ("Verify exitoso");
              result = FPI_MATCH_SUCCESS;
            }
          else
            {
              fp_info ("Verify: el dedo apoyado corresponde a otro slot");
              g_clear_pointer (&owned_print, g_object_unref);
            }
        }
      fpi_device_verify_report (device,
                                result,
                                g_steal_pointer (&owned_print),
                                NULL);
    }
}

static void
elanmoc2_identify_run_state (FpiSsm *ssm, FpDevice *device)
{
  FpiDeviceElanMoC2 *self = FPI_DEVICE_ELANMOC2 (device);
  g_autoptr(GError) error = NULL;
  g_autoptr(GBytes) buffer_in = g_steal_pointer (&self->buffer_in);

  const guint8 *data_in = buffer_in ? g_bytes_get_data (buffer_in, NULL) : NULL;
  const gsize data_in_len = buffer_in ? g_bytes_get_size (buffer_in) : 0;

  switch (fpi_ssm_get_cur_state (ssm))
    {
    case IDENTIFY_GET_NUM_ENROLLED:
      elanmoc2_perform_get_num_enrolled (self, ssm);
      break;

    case IDENTIFY_CHECK_NUM_ENROLLED:
      if (data_in_len < 2)
        {
          error = elanmoc2_get_num_enrolled_retry_or_error (self,
                                                            ssm,
                                                            IDENTIFY_GET_NUM_ENROLLED);
          if (error != NULL)
            {
              elanmoc2_identify_verify_complete (device, g_steal_pointer (&error));
              fpi_ssm_mark_completed (g_steal_pointer (&self->ssm));
            }
          break;
        }

      self->enrolled_num = data_in[1];
      if (self->enrolled_num == 0)
        {
          fp_info ("No hay huellas almacenadas en el sensor");
          elanmoc2_identify_verify_report_print (device, NULL);
          elanmoc2_identify_verify_complete (device, NULL);
          fpi_ssm_mark_completed (g_steal_pointer (&self->ssm));
          break;
        }
      fpi_ssm_next_state (ssm);
      break;

    case IDENTIFY_IDENTIFY: {
        g_autoptr(GByteArray) buffer_out = elanmoc2_prepare_cmd (self, &cmd_identify);
        if (buffer_out == NULL)
          {
            fpi_ssm_next_state (ssm);
            break;
          }
        elanmoc2_cmd_transceive (device, &cmd_identify, buffer_out);
        fpi_device_report_finger_status (device, FP_FINGER_STATUS_NEEDED);
        break;
      }

    case IDENTIFY_GET_FINGER_INFO: {
        fpi_device_report_finger_status (device, FP_FINGER_STATUS_PRESENT);
        gboolean can_retry = FALSE;
        error = elanmoc2_get_finger_error (self, buffer_in, &can_retry);
        if (error != NULL)
          {
            gboolean is_identify =
              fpi_device_get_current_action (device) == FPI_DEVICE_ACTION_IDENTIFY;

            fpi_device_report_finger_status (device, FP_FINGER_STATUS_NONE);

            if (can_retry)
              {
                if (is_identify)
                  fpi_device_identify_report (device, NULL, NULL, g_steal_pointer (&error));
                else
                  fpi_device_verify_report (device, FPI_MATCH_ERROR, NULL, g_steal_pointer (&error));

                elanmoc2_identify_verify_complete (device, NULL);
              }
            else if (g_error_matches (error, FP_DEVICE_ERROR, FP_DEVICE_ERROR_DATA_NOT_FOUND))
              {
                g_clear_error (&error);
                if (is_identify)
                  fpi_device_identify_report (device, NULL, NULL, NULL);
                else
                  fpi_device_verify_report (device, FPI_MATCH_FAIL, NULL, NULL);

                elanmoc2_identify_verify_complete (device, NULL);
              }
            else
              {
                elanmoc2_identify_verify_complete (device, g_steal_pointer (&error));
              }

            fpi_ssm_mark_completed (g_steal_pointer (&self->ssm));
            break;
          }

        self->print_index = data_in[1];
        self->finger_info_retries = 0;
        fpi_ssm_next_state (ssm);
        break;
      }

    case IDENTIFY_SEND_FINGER_INFO: {
        g_autoptr(GByteArray) buffer_out = elanmoc2_prepare_cmd (self, &cmd_finger_info);
        if (buffer_out == NULL)
          {
            fpi_ssm_next_state (ssm);
            break;
          }
        self->finger_info_retries++;
        buffer_out->data[3] = (guint8) self->print_index;
        elanmoc2_cmd_transceive_full (device, &cmd_finger_info, buffer_out, FALSE);
        break;
      }

    case IDENTIFY_CHECK_FINGER_INFO: {
        /* En 04f3:0c8e la primera consulta tras identify puede responder con un
         * ACK corto de 2 bytes (40 00) antes de devolver los 64 bytes con FP1-... */
        if (data_in_len < 8 && self->finger_info_retries < ELANMOC2_FINGER_INFO_RETRIES)
          {
            fp_info ("Respuesta corta (%" G_GSIZE_FORMAT " bytes) en finger_info; reintentando (%u/%d)",
                     data_in_len, self->finger_info_retries, ELANMOC2_FINGER_INFO_RETRIES);
            fpi_ssm_jump_to_state_delayed (ssm,
                                           IDENTIFY_SEND_FINGER_INFO,
                                           ELANMOC2_FINGER_INFO_DELAY_MS);
            break;
          }

        fpi_device_report_finger_status (device, FP_FINGER_STATUS_NONE);

        if (data_in_len < 8)
          {
            elanmoc2_identify_verify_report_print (device, NULL);
            elanmoc2_identify_verify_complete (device, NULL);
            fpi_ssm_mark_completed (g_steal_pointer (&self->ssm));
            break;
          }

        FpPrint *print = elanmoc2_print_new_from_finger_info (self,
                                                              (guint8) self->print_index,
                                                              buffer_in);
        elanmoc2_identify_verify_report_print (device, print);
        elanmoc2_identify_verify_complete (device, NULL);
        fpi_ssm_mark_completed (g_steal_pointer (&self->ssm));
        break;
      }

    default:
      break;
    }
}

static void
elanmoc2_identify_verify (FpDevice *device)
{
  FpiDeviceElanMoC2 *self = FPI_DEVICE_ELANMOC2 (device);

  self->enrolled_num_retries = 0;
  self->finger_info_retries = 0;
  self->ssm = fpi_ssm_new (device, elanmoc2_identify_run_state, IDENTIFY_NUM_STATES);
  fpi_ssm_start (self->ssm, elanmoc2_ssm_completed_callback);
}

static void
elanmoc2_list_ssm_completed_callback (FpiSsm *ssm, FpDevice *device, GError *error)
{
  FpiDeviceElanMoC2 *self = FPI_DEVICE_ELANMOC2 (device);

  g_clear_pointer (&self->list_result, g_ptr_array_unref);
  elanmoc2_ssm_completed_callback (ssm, device, error);
}

static void
elanmoc2_list_run_state (FpiSsm *ssm, FpDevice *device)
{
  FpiDeviceElanMoC2 *self = FPI_DEVICE_ELANMOC2 (device);
  g_autoptr(GError) error = NULL;
  g_autoptr(GBytes) buffer_in = g_steal_pointer (&self->buffer_in);

  const guint8 *data_in = buffer_in ? g_bytes_get_data (buffer_in, NULL) : NULL;
  const gsize data_in_len = buffer_in ? g_bytes_get_size (buffer_in) : 0;

  switch (fpi_ssm_get_cur_state (ssm))
    {
    case LIST_GET_NUM_ENROLLED:
      elanmoc2_perform_get_num_enrolled (self, ssm);
      break;

    case LIST_CHECK_NUM_ENROLLED:
      if (data_in_len < 2)
        {
          error = elanmoc2_get_num_enrolled_retry_or_error (self,
                                                            ssm,
                                                            LIST_GET_NUM_ENROLLED);
          if (error != NULL)
            {
              g_clear_pointer (&self->list_result, g_ptr_array_unref);
              fpi_device_list_complete (device, NULL, g_steal_pointer (&error));
              fpi_ssm_mark_completed (g_steal_pointer (&self->ssm));
            }
          break;
        }

      self->enrolled_num = data_in[1];
      if (self->enrolled_num == 0)
        {
          fpi_device_list_complete (device, g_steal_pointer (&self->list_result), NULL);
          fpi_ssm_mark_completed (g_steal_pointer (&self->ssm));
          break;
        }

      self->print_index = 0;
      self->finger_info_retries = 0;
      fpi_ssm_next_state (ssm);
      break;

    case LIST_GET_FINGER_INFO: {
        g_autoptr(GByteArray) buffer_out = elanmoc2_prepare_cmd (self, &cmd_finger_info);
        if (buffer_out == NULL)
          {
            fpi_ssm_next_state (ssm);
            break;
          }
        self->finger_info_retries++;
        buffer_out->data[3] = (guint8) self->print_index;
        elanmoc2_cmd_transceive_full (device, &cmd_finger_info, buffer_out, FALSE);
        break;
      }

    case LIST_CHECK_FINGER_INFO:
      if (data_in_len < 8 && self->finger_info_retries < ELANMOC2_FINGER_INFO_RETRIES)
        {
          fpi_ssm_jump_to_state_delayed (ssm,
                                         LIST_GET_FINGER_INFO,
                                         ELANMOC2_FINGER_INFO_DELAY_MS);
          break;
        }

      if (buffer_in != NULL && elanmoc2_finger_info_is_present (self, buffer_in))
        {
          FpPrint *print = elanmoc2_print_new_from_finger_info (self,
                                                                (guint8) self->print_index,
                                                                buffer_in);
          g_ptr_array_add (self->list_result, g_object_ref_sink (print));
        }

      self->finger_info_retries = 0;
      if (++self->print_index < ELANMOC2_MAX_PRINTS)
        {
          fpi_ssm_jump_to_state (ssm, LIST_GET_FINGER_INFO);
        }
      else
        {
          fpi_device_list_complete (device, g_steal_pointer (&self->list_result), NULL);
          fpi_ssm_mark_completed (g_steal_pointer (&self->ssm));
        }
      break;

    default:
      break;
    }
}

static void
elanmoc2_list (FpDevice *device)
{
  FpiDeviceElanMoC2 *self = FPI_DEVICE_ELANMOC2 (device);

  self->enrolled_num_retries = 0;
  self->finger_info_retries = 0;
  self->list_result = g_ptr_array_new_with_free_func (g_object_unref);
  self->ssm = fpi_ssm_new (device, elanmoc2_list_run_state, LIST_NUM_STATES);
  fpi_ssm_start (self->ssm, elanmoc2_list_ssm_completed_callback);
}

static void
elanmoc2_enroll_ssm_completed_callback (FpiSsm *ssm, FpDevice *device, GError *error)
{
  FpiDeviceElanMoC2 *self = FPI_DEVICE_ELANMOC2 (device);

  self->enroll_print = NULL;
  elanmoc2_ssm_completed_callback (ssm, device, error);
}

static void
elanmoc2_enroll_run_state (FpiSsm *ssm, FpDevice *device)
{
  FpiDeviceElanMoC2 *self = FPI_DEVICE_ELANMOC2 (device);
  g_autoptr(GError) error = NULL;
  g_autoptr(GBytes) buffer_in = g_steal_pointer (&self->buffer_in);

  const guint8 *data_in = buffer_in ? g_bytes_get_data (buffer_in, NULL) : NULL;
  const gsize data_in_len = buffer_in ? g_bytes_get_size (buffer_in) : 0;

  g_assert_nonnull (self->enroll_print);

  switch (fpi_ssm_get_cur_state (ssm))
    {
    case ENROLL_GET_NUM_ENROLLED:
      elanmoc2_perform_get_num_enrolled (self, ssm);
      break;

    case ENROLL_CHECK_NUM_ENROLLED:
      if (data_in_len < 2)
        {
          error = elanmoc2_get_num_enrolled_retry_or_error (self,
                                                            ssm,
                                                            ENROLL_GET_NUM_ENROLLED);
          if (error != NULL)
            {
              fpi_device_enroll_complete (device, NULL, g_steal_pointer (&error));
              fpi_ssm_mark_completed (g_steal_pointer (&self->ssm));
              self->enroll_print = NULL;
            }
          break;
        }

      self->enrolled_num = data_in[1];
      if (self->enrolled_num >= ELANMOC2_MAX_PRINTS)
        {
          error = fpi_device_error_new_msg (FP_DEVICE_ERROR_DATA_FULL,
                                            "Memoria del sensor llena (máximo 10 huellas)");
          fpi_device_enroll_complete (device, NULL, g_steal_pointer (&error));
          fpi_ssm_mark_completed (g_steal_pointer (&self->ssm));
          self->enroll_print = NULL;
        }
      else if (self->enrolled_num == 0)
        {
          self->target_slot = 0;
          fpi_ssm_jump_to_state (ssm, ENROLL_ENROLL);
        }
      else
        {
          self->scan_slot = 0;
          fpi_ssm_next_state (ssm);
        }
      break;

    case ENROLL_FIND_FREE_SLOT: {
        g_autoptr(GByteArray) buffer_out = elanmoc2_prepare_cmd (self, &cmd_finger_info);
        if (buffer_out == NULL)
          {
            self->target_slot = self->enrolled_num;
            fpi_ssm_jump_to_state (ssm, ENROLL_EARLY_REENROLL_CHECK);
            break;
          }
        buffer_out->data[3] = (guint8) self->scan_slot;
        elanmoc2_cmd_transceive_full (device, &cmd_finger_info, buffer_out, FALSE);
        break;
      }

    case ENROLL_CHECK_FREE_SLOT: {
        guint offset = elanmoc2_get_user_id_offset (self);
        gboolean slot_empty = (data_in_len >= offset + 2 &&
                               data_in[offset] == 0x00 &&
                               data_in[offset + 1] == 0x00);

        if (slot_empty)
          {
            self->target_slot = self->scan_slot;
            fp_info ("Slot libre detectado para nuevo enrolamiento: %u", self->target_slot);
            fpi_ssm_next_state (ssm);
          }
        else if (++self->scan_slot < ELANMOC2_MAX_PRINTS)
          {
            fpi_ssm_jump_to_state (ssm, ENROLL_FIND_FREE_SLOT);
          }
        else
          {
            error = fpi_device_error_new_msg (FP_DEVICE_ERROR_DATA_FULL,
                                              "No quedan slots libres en el sensor");
            fpi_device_enroll_complete (device, NULL, g_steal_pointer (&error));
            fpi_ssm_mark_completed (g_steal_pointer (&self->ssm));
            self->enroll_print = NULL;
          }
        break;
      }

    case ENROLL_EARLY_REENROLL_CHECK: {
        g_autoptr(GByteArray) buffer_out = elanmoc2_prepare_cmd (self, &cmd_identify);
        if (buffer_out == NULL)
          {
            fpi_ssm_next_state (ssm);
            break;
          }
        elanmoc2_cmd_transceive (device, &cmd_identify, buffer_out);
        fpi_device_report_finger_status (device, FP_FINGER_STATUS_NEEDED);
        break;
      }

    case ENROLL_GET_ENROLLED_FINGER_INFO: {
        fpi_device_report_finger_status (device, FP_FINGER_STATUS_PRESENT);
        if (data_in_len < 2)
          {
            fpi_ssm_jump_to_state (ssm, ENROLL_EARLY_REENROLL_CHECK);
            break;
          }

        /* 0xfd = Dedo aún no registrado -> proceder a enrolar en slot libre */
        if (data_in[1] == ELANMOC2_RESP_NOT_ENROLLED)
          {
            fpi_device_enroll_progress (device, self->enroll_stage, NULL, NULL);
            fpi_ssm_jump_to_state (ssm, ENROLL_ENROLL);
            break;
          }

        gboolean can_retry = FALSE;
        error = elanmoc2_get_finger_error (self, buffer_in, &can_retry);
        if (error != NULL)
          {
            if (can_retry)
              {
                fpi_device_enroll_progress (device,
                                            self->enroll_stage,
                                            NULL,
                                            g_steal_pointer (&error));
                fpi_ssm_jump_to_state (ssm, ENROLL_EARLY_REENROLL_CHECK);
              }
            else
              {
                fpi_device_enroll_complete (device, NULL, g_steal_pointer (&error));
                fpi_ssm_mark_completed (g_steal_pointer (&self->ssm));
                self->enroll_print = NULL;
              }
            break;
          }

        /* El dedo ya existía en el slot data_in[1]: obtener su info para reemplazarlo */
        self->print_index = data_in[1];
        g_autoptr(GByteArray) buffer_out = elanmoc2_prepare_cmd (self, &cmd_finger_info);
        if (buffer_out == NULL)
          {
            fpi_ssm_next_state (ssm);
            break;
          }
        buffer_out->data[3] = (guint8) self->print_index;
        elanmoc2_cmd_transceive_full (device, &cmd_finger_info, buffer_out, FALSE);
        break;
      }

    case ENROLL_ATTEMPT_DELETE: {
        fpi_device_report_finger_status (device, FP_FINGER_STATUS_NONE);
        if (data_in_len < 8)
          {
            /* Si finger_info dio respuesta corta, reintentar lectura de info */
            g_autoptr(GByteArray) retry_out = elanmoc2_prepare_cmd (self, &cmd_finger_info);
            retry_out->data[3] = (guint8) self->print_index;
            elanmoc2_cmd_transceive_full (device, &cmd_finger_info, retry_out, FALSE);
            fpi_ssm_jump_to_state (ssm, ENROLL_ATTEMPT_DELETE);
            break;
          }

        g_autoptr(GBytes) user_id = elanmoc2_get_user_id_string (self, buffer_in);
        g_autoptr(GByteArray) buffer_out = elanmoc2_prepare_cmd (self, &cmd_delete);
        if (buffer_out == NULL)
          {
            fpi_ssm_next_state (ssm);
            break;
          }

        gsize uid_size = 0;
        const guint8 *uid_ptr = g_bytes_get_data (user_id, &uid_size);
        gsize copy_len = MIN ((gsize) (cmd_delete.out_len - 4), uid_size);

        buffer_out->data[3] = 0xf0 | (self->print_index + 5);
        if (uid_ptr != NULL && copy_len > 0)
          memcpy (&buffer_out->data[4], uid_ptr, copy_len);

        elanmoc2_cmd_transceive_full (device, &cmd_delete, buffer_out, FALSE);
        break;
      }

    case ENROLL_CHECK_DELETED:
      if (data_in_len >= 2 && data_in[1] == 0)
        {
          if (self->enrolled_num > 0)
            self->enrolled_num--;
          self->target_slot = self->print_index;
          fpi_device_enroll_progress (device, self->enroll_stage, NULL, NULL);
          fpi_ssm_jump_to_state (ssm, ENROLL_ENROLL);
        }
      else if (self->dev_type & ELANMOC2_QUIRK_NO_WIPE_FALLBACK)
        {
          error = fpi_device_error_new_msg (FP_DEVICE_ERROR_DATA_DUPLICATE,
                                            "Esta huella ya está registrada; elimínala primero antes de volver a registrarla");
          fpi_device_enroll_complete (device, NULL, g_steal_pointer (&error));
          fpi_ssm_mark_completed (g_steal_pointer (&self->ssm));
          self->enroll_print = NULL;
        }
      else
        {
          fpi_ssm_jump_to_state (ssm, ENROLL_WIPE_SENSOR);
        }
      break;

    case ENROLL_WIPE_SENSOR: {
        g_autoptr(GByteArray) buffer_out = elanmoc2_prepare_cmd (self, &cmd_wipe_sensor);
        if (buffer_out == NULL)
          {
            fpi_ssm_next_state (ssm);
            break;
          }
        self->enrolled_num = 0;
        self->print_index = 0;
        self->target_slot = 0;
        elanmoc2_cmd_transceive (device, &cmd_wipe_sensor, buffer_out);
        break;
      }

    case ENROLL_ENROLL: {
        g_autoptr(GByteArray) buffer_out = elanmoc2_prepare_cmd (self, &cmd_enroll);
        if (buffer_out == NULL)
          {
            fpi_ssm_next_state (ssm);
            break;
          }
        buffer_out->data[3] = (guint8) self->target_slot;
        buffer_out->data[4] = (guint8) self->enroll_times;
        buffer_out->data[5] = (guint8) self->enroll_stage;
        buffer_out->data[6] = 0;
        elanmoc2_cmd_transceive (device, &cmd_enroll, buffer_out);
        fpi_device_report_finger_status (device, FP_FINGER_STATUS_NEEDED);
        break;
      }

    case ENROLL_CHECK_ENROLLED: {
        fpi_device_report_finger_status (device, FP_FINGER_STATUS_PRESENT);
        if (data_in_len < 2)
          {
            fpi_ssm_jump_to_state (ssm, ENROLL_ENROLL);
            break;
          }

        gboolean stage_ok = (data_in[1] == 0x00) ||
                            ((self->dev_type & ELANMOC2_QUIRK_ENROLL_CODE3_OK) &&
                             data_in[1] == 0x03);

        if (stage_ok)
          {
            self->enroll_stage++;
            fpi_device_enroll_progress (device,
                                        self->enroll_stage,
                                        self->enroll_print,
                                        NULL);
            if (self->enroll_stage >= self->enroll_times)
              {
                if (self->dev_type & ELANMOC2_QUIRK_SKIP_LATE_REENROLL)
                  fpi_ssm_jump_to_state (ssm, ENROLL_COMMIT);
                else
                  fpi_ssm_next_state (ssm);
                break;
              }
          }
        else
          {
            gboolean can_retry = FALSE;
            error = elanmoc2_get_finger_error (self, buffer_in, &can_retry);
            if (error != NULL)
              {
                if (data_in[1] == ELANMOC2_RESP_NOT_ENROLLED)
                  {
                    g_clear_error (&error);
                    error = fpi_device_retry_new_msg (FP_DEVICE_RETRY_TOO_SHORT,
                                                      "Mantén el dedo un instante más sobre el lector");
                    can_retry = TRUE;
                  }

                if (can_retry)
                  {
                    fpi_device_enroll_progress (device,
                                                self->enroll_stage,
                                                NULL,
                                                g_steal_pointer (&error));
                  }
                else
                  {
                    fpi_device_enroll_complete (device, NULL, g_steal_pointer (&error));
                    fpi_ssm_mark_completed (g_steal_pointer (&self->ssm));
                    self->enroll_print = NULL;
                    break;
                  }
              }
          }

        fpi_ssm_jump_to_state (ssm, ENROLL_ENROLL);
        break;
      }

    case ENROLL_LATE_REENROLL_CHECK: {
        fpi_device_report_finger_status (device, FP_FINGER_STATUS_NONE);
        g_autoptr(GByteArray) buffer_out =
          elanmoc2_prepare_cmd (self, &cmd_check_enroll_collision);
        if (buffer_out == NULL)
          {
            fpi_ssm_next_state (ssm);
            break;
          }
        elanmoc2_cmd_transceive_full (device, &cmd_check_enroll_collision, buffer_out, FALSE);
        break;
      }

    case ENROLL_COMMIT: {
        fpi_device_report_finger_status (device, FP_FINGER_STATUS_NONE);

        if (!(self->dev_type & ELANMOC2_QUIRK_SKIP_LATE_REENROLL))
          {
            if (data_in_len >= 2 && data_in[1] != 0)
              {
                error = fpi_device_error_new_msg (FP_DEVICE_ERROR_DATA_DUPLICATE,
                                                  "Esta huella ya está registrada");
                fpi_device_enroll_complete (device, NULL, g_steal_pointer (&error));
                fpi_ssm_mark_completed (g_steal_pointer (&self->ssm));
                self->enroll_print = NULL;
                break;
              }
          }

        g_autoptr(GByteArray) buffer_out = elanmoc2_prepare_cmd (self, &cmd_commit);
        if (buffer_out == NULL)
          {
            fpi_ssm_next_state (ssm);
            break;
          }

        g_autofree gchar *user_id = fpi_print_generate_user_id (self->enroll_print);
        elanmoc2_print_set_data (self->enroll_print,
                                 (guchar) self->target_slot,
                                 (guchar) strlen (user_id),
                                 (const guchar *) user_id);

        buffer_out->data[3] = 0xf0 | (self->target_slot + 5);
        strncpy ((gchar *) &buffer_out->data[4], user_id, cmd_commit.out_len - 4);
        elanmoc2_cmd_transceive_full (device, &cmd_commit, buffer_out, FALSE);
        break;
      }

    case ENROLL_CHECK_COMMITTED:
      if (data_in_len < 2 || data_in[1] != 0)
        {
          guint8 code = data_in_len >= 2 ? data_in[1] : 0xff;
          error = fpi_device_error_new_msg (FP_DEVICE_ERROR_GENERAL,
                                            "Error al guardar la huella en el sensor (código 0x%02x)",
                                            code);
          fpi_device_enroll_complete (device, NULL, g_steal_pointer (&error));
          fpi_ssm_mark_completed (g_steal_pointer (&self->ssm));
          self->enroll_print = NULL;
        }
      else
        {
          FpPrint *completed_print = g_object_ref (self->enroll_print);
          self->enroll_print = NULL;
          fpi_device_enroll_complete (device, completed_print, NULL);
          fpi_ssm_mark_completed (g_steal_pointer (&self->ssm));
        }
      break;

    default:
      break;
    }
}

static void
elanmoc2_enroll (FpDevice *device)
{
  FpiDeviceElanMoC2 *self = FPI_DEVICE_ELANMOC2 (device);

  self->enroll_stage = 0;
  self->enrolled_num_retries = 0;
  self->scan_slot = 0;
  self->target_slot = 0;
  fpi_device_get_enroll_data (device, &self->enroll_print);

  self->ssm = fpi_ssm_new (device, elanmoc2_enroll_run_state, ENROLL_NUM_STATES);
  fpi_ssm_start (self->ssm, elanmoc2_enroll_ssm_completed_callback);
}

static void
elanmoc2_delete_run_state (FpiSsm *ssm, FpDevice *device)
{
  FpiDeviceElanMoC2 *self = FPI_DEVICE_ELANMOC2 (device);
  g_autoptr(GError) error = NULL;
  g_autoptr(GBytes) buffer_in = g_steal_pointer (&self->buffer_in);

  const guint8 *data_in = buffer_in ? g_bytes_get_data (buffer_in, NULL) : NULL;
  const gsize data_in_len = buffer_in ? g_bytes_get_size (buffer_in) : 0;

  switch (fpi_ssm_get_cur_state (ssm))
    {
    case DELETE_GET_NUM_ENROLLED:
      elanmoc2_perform_get_num_enrolled (self, ssm);
      break;

    case DELETE_DELETE: {
        if (data_in_len < 2)
          {
            error = elanmoc2_get_num_enrolled_retry_or_error (self,
                                                              ssm,
                                                              DELETE_GET_NUM_ENROLLED);
            if (error != NULL)
              {
                fpi_device_delete_complete (device, g_steal_pointer (&error));
                fpi_ssm_mark_completed (g_steal_pointer (&self->ssm));
              }
            break;
          }

        self->enrolled_num = data_in[1];
        if (self->enrolled_num == 0)
          {
            fpi_device_delete_complete (device, NULL);
            fpi_ssm_mark_completed (g_steal_pointer (&self->ssm));
            break;
          }

        FpPrint *print = NULL;
        fpi_device_get_delete_data (device, &print);

        guchar finger_id = 0xff;
        guchar user_id_len = 0;
        g_autofree guchar *user_id = NULL;
        elanmoc2_print_get_data (print, &finger_id, &user_id_len, &user_id);

        g_autoptr(GByteArray) buffer_out = elanmoc2_prepare_cmd (self, &cmd_delete);
        if (buffer_out == NULL)
          {
            fpi_ssm_next_state (ssm);
            break;
          }

        buffer_out->data[3] = 0xf0 | (finger_id + 5);
        memcpy (&buffer_out->data[4],
                user_id,
                MIN ((gsize) (cmd_delete.out_len - 4), (gsize) user_id_len));
        elanmoc2_cmd_transceive_full (device, &cmd_delete, buffer_out, FALSE);
        break;
      }

    case DELETE_CHECK_DELETED:
      if (data_in_len >= 2 && data_in[1] != 0 && data_in[1] != ELANMOC2_RESP_NOT_ENROLLED)
        fp_info ("Aviso en borrado de slot: código 0x%02x (tratado como eliminado)", data_in[1]);

      fpi_device_delete_complete (device, NULL);
      fpi_ssm_mark_completed (g_steal_pointer (&self->ssm));
      break;

    default:
      break;
    }
}

static void
elanmoc2_delete (FpDevice *device)
{
  FpiDeviceElanMoC2 *self = FPI_DEVICE_ELANMOC2 (device);

  self->enrolled_num_retries = 0;
  self->ssm = fpi_ssm_new (device, elanmoc2_delete_run_state, DELETE_NUM_STATES);
  fpi_ssm_start (self->ssm, elanmoc2_ssm_completed_callback);
}

static void
elanmoc2_clear_storage_run_state (FpiSsm *ssm, FpDevice *device)
{
  FpiDeviceElanMoC2 *self = FPI_DEVICE_ELANMOC2 (device);
  g_autoptr(GError) error = NULL;
  g_autoptr(GBytes) buffer_in = g_steal_pointer (&self->buffer_in);

  const guint8 *data_in = buffer_in ? g_bytes_get_data (buffer_in, NULL) : NULL;
  const gsize data_in_len = buffer_in ? g_bytes_get_size (buffer_in) : 0;

  switch (fpi_ssm_get_cur_state (ssm))
    {
    case CLEAR_STORAGE_WIPE_SENSOR: {
        g_autoptr(GByteArray) buffer_out = elanmoc2_prepare_cmd (self, &cmd_wipe_sensor);
        if (buffer_out == NULL)
          {
            fpi_ssm_next_state (ssm);
            break;
          }
        elanmoc2_cmd_transceive (device, &cmd_wipe_sensor, buffer_out);
        break;
      }

    case CLEAR_STORAGE_WAIT_SENSOR: {
        /* Drenar eventual ACK en EP 0x83 sin fallar si no hay respuesta y
         * dar tiempo al borrado físico de flash interna (~5 s). */
        g_autoptr(FpiUsbTransfer) drain = fpi_usb_transfer_new (device);
        drain->short_is_error = FALSE;
        fpi_usb_transfer_fill_bulk (drain, ELANMOC2_EP_CMD_IN, ELANMOC2_USB_RX_BUF_SIZE);
        fpi_usb_transfer_submit_sync (drain, ELANMOC2_USB_CANCEL_TIMEOUT, NULL);

        fpi_ssm_next_state_delayed (ssm, ELANMOC2_WIPE_WAIT_MS);
        break;
      }

    case CLEAR_STORAGE_GET_NUM_ENROLLED:
      elanmoc2_perform_get_num_enrolled (self, ssm);
      break;

    case CLEAR_STORAGE_CHECK_NUM_ENROLLED:
      if (data_in_len < 2)
        {
          error = elanmoc2_get_num_enrolled_retry_or_error (self,
                                                            ssm,
                                                            CLEAR_STORAGE_GET_NUM_ENROLLED);
          if (error != NULL)
            {
              fpi_device_clear_storage_complete (device, g_steal_pointer (&error));
              fpi_ssm_mark_completed (g_steal_pointer (&self->ssm));
            }
          break;
        }

      self->enrolled_num = data_in[1];
      if (self->enrolled_num != 0)
        error = fpi_device_error_new_msg (FP_DEVICE_ERROR_GENERAL,
                                          "El borrado del sensor dejó %u huellas activas",
                                          self->enrolled_num);

      fpi_device_clear_storage_complete (device, g_steal_pointer (&error));
      fpi_ssm_mark_completed (g_steal_pointer (&self->ssm));
      break;

    default:
      break;
    }
}

static void
elanmoc2_clear_storage (FpDevice *device)
{
  FpiDeviceElanMoC2 *self = FPI_DEVICE_ELANMOC2 (device);

  self->enrolled_num_retries = 0;
  self->ssm = fpi_ssm_new (device, elanmoc2_clear_storage_run_state, CLEAR_STORAGE_NUM_STATES);
  fpi_ssm_start (self->ssm, elanmoc2_ssm_completed_callback);
}

static void
fpi_device_elanmoc2_init (FpiDeviceElanMoC2 *self)
{
}

static const FpIdEntry elanmoc2_id_table[] = {
  {.vid = ELANMOC2_VEND_ID, .pid = 0x0c00, .driver_data = ELANMOC2_ALL_DEV},
  {.vid = ELANMOC2_VEND_ID, .pid = 0x0c4c, .driver_data = ELANMOC2_ALL_DEV},
  {.vid = ELANMOC2_VEND_ID, .pid = 0x0c5e, .driver_data = ELANMOC2_DEV_0C5E},
  {.vid = ELANMOC2_VEND_ID, .pid = 0x0c7c, .driver_data = ELANMOC2_ALL_DEV},
  {.vid = ELANMOC2_VEND_ID, .pid = 0x0c8e, .driver_data = ELANMOC2_DEV_0C8E},
  {.vid = ELANMOC2_VEND_ID, .pid = 0x0c90, .driver_data = ELANMOC2_ALL_DEV},
  {.vid = 0, .pid = 0, .driver_data = 0}
};

static void
fpi_device_elanmoc2_class_init (FpiDeviceElanMoC2Class *klass)
{
  FpDeviceClass *dev_class = FP_DEVICE_CLASS (klass);

  dev_class->id = FP_COMPONENT;
  dev_class->full_name = ELANMOC2_DRIVER_FULLNAME;

  dev_class->type = FP_DEVICE_TYPE_USB;
  dev_class->scan_type = FP_SCAN_TYPE_PRESS;
  dev_class->id_table = elanmoc2_id_table;

  dev_class->nr_enroll_stages = ELANMOC2_ENROLL_TIMES;
  dev_class->temp_hot_seconds = -1;

  dev_class->open = elanmoc2_open;
  dev_class->close = elanmoc2_close;
  dev_class->identify = elanmoc2_identify_verify;
  dev_class->verify = elanmoc2_identify_verify;
  dev_class->enroll = elanmoc2_enroll;
  dev_class->delete = elanmoc2_delete;
  dev_class->clear_storage = elanmoc2_clear_storage;
  dev_class->list = elanmoc2_list;
  dev_class->cancel = elanmoc2_cancel;

  fpi_device_class_auto_initialize_features (dev_class);
  dev_class->features |= FP_DEVICE_FEATURE_DUPLICATES_CHECK;
  dev_class->features |= FP_DEVICE_FEATURE_UPDATE_PRINT;
}
