/**
 * @file cmd_firmware_update.c
 * @brief Z-Wave Host API Firmware Update Command (FUNC_ID_FIRMWARE_UPDATE, 0x3E)
 *
 * The host writes a GBL file into the bootloader's storage slot while the
 * controller keeps running. Perform verifies the file, checks it against the
 * requested target and reboots into the bootloader, which installs it.
 *
 * HOST->ZW: 0x3E | 0x00 (Prepare) | sessionId
 * HOST->ZW: 0x3E | 0x01 (Write) | offset[4, MSB first] | length[2, MSB first] | data[length] | sessionId
 * HOST->ZW: 0x3E | 0x02 (Perform) | target | sessionId
 * ZW->HOST (RES): 0x3E | subCommand | accepted
 * ZW->HOST (REQ): 0x3E | sessionId | status
 *
 * The response is the generic Response Status field: 0x01 accepts the request
 * and 0x00 rejects it. Frames that can't be parsed, Write and Perform without a
 * successful Prepare, requests while the reboot is pending, and requests whose
 * callback doesn't fit into the full callback queue are rejected.
 * An accepted request reports its result in the callback, as a value from the
 * firmware update status table. Rejected requests and session ID 0 get no callback.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "em_device.h"
#include "app.h"
#include "btl_interface.h"
#include "btl_interface_storage.h"
#include "cmd_handlers.h"
#include "comm_interface.h"
#include "AppTimer.h"
#include "QueueNotifying.h"
#include "SwTimer.h"
#include "ZAF_Common_interface.h"
#include "ZW_application_transport_interface.h"
#include "zpal_bootloader.h"
#include "zpal_watchdog.h"
#include "cmd_firmware_update.h"

// Defined in app.c
bool IsSerialTransmitPending(void);
bool IsCallbackQueueFull(void);

#ifndef FUNC_ID_FIRMWARE_UPDATE
#define FUNC_ID_FIRMWARE_UPDATE 0x3E
#endif

// The update needs a bootloader with at least one storage slot, and it uses slot 0
#define FW_UPDATE_SLOT_ID 0

#define FW_UPDATE_WRITE_HEADER_LEN 7 // subCommand + offset + length

// The write buffer holds up to 3 bytes from the previous chunk plus one full chunk
#define FW_UPDATE_WRITE_BUFFER_SIZE (3 + RECEIVE_BUFFER_SIZE)

// zpal_bootloader_write_data() splits longer writes into 255-byte parts, which aren't a multiple of 4
_Static_assert(FW_UPDATE_WRITE_BUFFER_SIZE <= 255, "a write from the buffer must fit one zpal_bootloader_write_data() part");

// Values from the series 2 GBL parser, which doesn't export them to applications
#define BTL_IMAGE_CONTENT_APPLICATION 0x01U
#define BTL_IMAGE_CONTENT_BOOTLOADER  0x02U
#define BTL_IMAGE_CONTENT_SE          0x04U

// `ImageProperties_t` of the series 2 GBL parser, which starts the verification context.
// The offsets are taken from the DWARF info of bootloader 3.2.2 (Simplicity SDK 2026.6.1).
typedef struct
{
  uint8_t contents;
  uint8_t instructions;
  bool imageCompleted;
  bool imageVerified;
  uint32_t bootloaderVersion;
  ApplicationData_t application;
  uint32_t bootloaderUpgradeSize;
} staged_image_properties_t;

_Static_assert(offsetof(staged_image_properties_t, bootloaderVersion) == 4, "ImageProperties_t layout");
_Static_assert(offsetof(staged_image_properties_t, application) == 8, "ImageProperties_t layout");
_Static_assert(offsetof(staged_image_properties_t, bootloaderUpgradeSize) == 36, "ImageProperties_t layout");
_Static_assert(sizeof(staged_image_properties_t) <= BOOTLOADER_STORAGE_VERIFICATION_CONTEXT_SIZE, "context size");

// The reboot timer checks this often whether the host has ACKed the Perform response and callback
#define FW_UPDATE_REBOOT_POLL_MS 10
// The reboot happens after this long even if the host hasn't ACKed them.
// The response and the callback each take up to 6 s with MAX_SERIAL_RETRY retransmissions at the 1.5 s ACK timeout.
#define FW_UPDATE_REBOOT_MAX_WAIT_MS 15000

typedef enum
{
  FW_UPDATE_CMD_PREPARE = 0x00,
  FW_UPDATE_CMD_WRITE = 0x01,
  FW_UPDATE_CMD_PERFORM = 0x02,
} fw_update_cmd_t;

typedef enum
{
  FW_UPDATE_TARGET_FIRMWARE = 0x01,
  FW_UPDATE_TARGET_BOOTLOADER = 0x02,
} fw_update_target_t;

typedef enum
{
  FW_UPDATE_STATUS_OK = 0x00,
  FW_UPDATE_STATUS_TOO_BIG = 0x01,
  FW_UPDATE_STATUS_FIRMWARE_UPDATE_NOT_SUPPORTED = 0x02,
  FW_UPDATE_STATUS_BOOTLOADER_UPDATE_NOT_SUPPORTED = 0x03,
  FW_UPDATE_STATUS_WRONG_CHECKSUM = 0x04,
  FW_UPDATE_STATUS_INVALID_HEADER = 0x05,
  FW_UPDATE_STATUS_INVALID_SIGNATURE = 0x06,
  FW_UPDATE_STATUS_FIRMWARE_MISMATCH = 0x07,
  FW_UPDATE_STATUS_HARDWARE_MISMATCH = 0x08,
  FW_UPDATE_STATUS_DOWNGRADE_NOT_SUPPORTED = 0x09,
  FW_UPDATE_STATUS_UNSUPPORTED_TARGET = 0x0A,
  FW_UPDATE_STATUS_FAILED_TO_PREPARE = 0x0B,
  FW_UPDATE_STATUS_NOT_SUPPORTED = 0xFF,
} fw_update_status_t;

typedef enum
{
  FW_UPDATE_STATE_IDLE,
  // Prepare erased the slot. Write and Perform are allowed. A failed Perform invalidates the file and returns to IDLE.
  FW_UPDATE_STATE_WRITING,
  // A successful Perform waits for the host to receive its response and callback, then reboots into the bootloader.
  // Every request is rejected meanwhile.
  FW_UPDATE_STATE_REBOOTING,
} fw_update_state_t;

static fw_update_state_t update_state = FW_UPDATE_STATE_IDLE;
static uint32_t slot_address;
static uint32_t slot_length;
// Number of file bytes accepted so far. Chunks must continue from here.
static uint32_t received_length;
// Bytes after the last full flash word. They are written once 4 bytes are complete.
static uint8_t pending_length;
// `write_buffer` collects chunk bytes into whole flash words. Flash writes need a word-aligned source.
static uint8_t write_buffer[FW_UPDATE_WRITE_BUFFER_SIZE] __attribute__((aligned(4)));
// `header_word` holds the file's first word, which contains the GBL header tag. Perform writes it last.
static uint8_t header_word[4] __attribute__((aligned(4)));
static bool header_held;
// `verify_context` holds the bootloader's parser state while it verifies the file. check_contents() reads it afterwards.
static uint8_t verify_context[BOOTLOADER_STORAGE_VERIFICATION_CONTEXT_SIZE] __attribute__((aligned(4)));

// The reboot timer delays the reboot after a successful Perform until the host has its response and callback
static SSwTimer reboot_timer;
static bool reboot_timer_registered = false;
static uint32_t reboot_wait_ms;
static void reboot_timer_callback(SSwTimer *timer);

#define FW_UPDATE_RESPONSE_REJECTED 0x00
#define FW_UPDATE_RESPONSE_ACCEPTED 0x01

// `response` must outlive the handler, because Respond() keeps only a pointer to it for retransmissions
static uint8_t response[2];

// Respond that the request was rejected, without a callback
static void reject(uint8_t sub_command)
{
  response[0] = sub_command;
  response[1] = FW_UPDATE_RESPONSE_REJECTED;
  Respond(FUNC_ID_FIRMWARE_UPDATE, response, sizeof(response));
}

// Respond that the request was accepted. Call before handling the request.
static void accept(uint8_t sub_command)
{
  response[0] = sub_command;
  response[1] = FW_UPDATE_RESPONSE_ACCEPTED;
  Respond(FUNC_ID_FIRMWARE_UPDATE, response, sizeof(response));
}

// Report the result of an accepted request. Session ID 0 gets no callback.
static void report(uint8_t session_id, fw_update_status_t status)
{
  if (session_id != 0) {
    const uint8_t callback[] = { session_id, (uint8_t)status };
    Request(FUNC_ID_FIRMWARE_UPDATE, (uint8_t *)callback, sizeof(callback));
  }
}

// Return whether the callback for `session_id` fits into the callback queue. Session ID 0 gets no callback.
static bool callback_fits(uint8_t session_id)
{
  return (session_id == 0) || !IsCallbackQueueFull();
}

// Get the address and length of the bootloader's storage slot
static fw_update_status_t find_slot(BootloaderStorageSlot_t *slot)
{
  // The storage functions must not be called before the capability check, because older bootloaders lack them
  BootloaderInformation_t info = { 0 };
  bootloader_getInfo(&info);
  if ((info.capabilities & BOOTLOADER_CAPABILITY_STORAGE) == 0) {
    return FW_UPDATE_STATUS_FIRMWARE_UPDATE_NOT_SUPPORTED;
  }

  if (zpal_bootloader_init() != ZPAL_STATUS_OK) {
    return FW_UPDATE_STATUS_FAILED_TO_PREPARE;
  }

  if (bootloader_getStorageSlotInfo(FW_UPDATE_SLOT_ID, slot) != BOOTLOADER_OK || slot->length == 0) {
    return FW_UPDATE_STATUS_FIRMWARE_UPDATE_NOT_SUPPORTED;
  }
  return FW_UPDATE_STATUS_OK;
}

// Get the storage slot ready to receive a new file
static fw_update_status_t prepare(void)
{
  update_state = FW_UPDATE_STATE_IDLE;

  BootloaderStorageSlot_t slot = { 0 };
  fw_update_status_t status = find_slot(&slot);
  if (status != FW_UPDATE_STATUS_OK) {
    return status;
  }

  // The slot length must be a multiple of 4, so finalize_write() can pad the last word without passing the slot end
  if (slot.length % 4 != 0) {
    return FW_UPDATE_STATUS_FIRMWARE_UPDATE_NOT_SUPPORTED;
  }

  // Register the timer that reboots into the bootloader after a successful Perform.
  // This happens here because Perform must not fail after it has accepted the file.
  if (!reboot_timer_registered) {
    reboot_timer_registered = AppTimerRegister(&reboot_timer, false, reboot_timer_callback);
  }
  if (!reboot_timer_registered) {
    return FW_UPDATE_STATUS_FAILED_TO_PREPARE;
  }

  // Erase the slot
  if (zpal_bootloader_erase_storage_slot() != ZPAL_STATUS_OK) {
    return FW_UPDATE_STATUS_FAILED_TO_PREPARE;
  }

  // Start a new file
  slot_address = slot.address;
  slot_length = slot.length;
  received_length = 0;
  pending_length = 0;
  header_held = false;
  update_state = FW_UPDATE_STATE_WRITING;
  return FW_UPDATE_STATUS_OK;
}

// Write `length` bytes from the word-aligned `data` at slot offset `offset`.
// The internal flash storage driver rejects writes whose address or length isn't a multiple of 4.
static bool write_words(uint32_t offset, uint8_t *data, uint16_t length)
{
  if ((offset % 4 != 0) || (length % 4 != 0)) {
    return false;
  }

  return zpal_bootloader_write_data(offset, data, length) == ZPAL_STATUS_OK;
}

// Append one chunk of the file to the slot. Call only in FW_UPDATE_STATE_WRITING.
static fw_update_status_t write_chunk(uint32_t offset, const uint8_t *data, uint16_t length)
{
  if ((offset > slot_length) || (length > slot_length - offset)) {
    return FW_UPDATE_STATUS_TOO_BIG;
  }

  // Accept only chunks that start at or before the end of the data received so far. Gaps aren't tracked.
  if (offset > received_length) {
    return FW_UPDATE_STATUS_TOO_BIG;
  }

  // Skip bytes the host sent again, for example after a lost response
  uint32_t skip = received_length - offset;
  if (skip >= length) {
    return FW_UPDATE_STATUS_OK;
  }
  data += skip;
  length -= skip;

  // Append the chunk to the bytes left over from the previous one
  memcpy(&write_buffer[pending_length], data, length);
  uint16_t buffered = pending_length + length;
  uint16_t aligned = buffered & ~3U;
  uint32_t flash_offset = received_length - pending_length;

  // Write the whole words and keep the remaining 0 to 3 bytes for the next chunk
  if (aligned > 0) {
    uint8_t *words = write_buffer;
    uint16_t words_length = aligned;

    // Hold back the first word, so the slot holds no valid file until Perform writes it
    if (flash_offset == 0) {
      memcpy(header_word, write_buffer, sizeof(header_word));
      header_held = true;
      words += sizeof(header_word);
      words_length -= sizeof(header_word);
      flash_offset += sizeof(header_word);
    }

    if (words_length > 0 && !write_words(flash_offset, words, words_length)) {
      update_state = FW_UPDATE_STATE_IDLE;
      return FW_UPDATE_STATUS_FAILED_TO_PREPARE;
    }
    memmove(write_buffer, &write_buffer[aligned], buffered - aligned);
  }

  pending_length = buffered - aligned;
  received_length += length;
  return FW_UPDATE_STATUS_OK;
}

// Write the bytes still left in `write_buffer`, so the whole file is in the slot
static fw_update_status_t finalize_write(void)
{
  // Write the last 1 to 3 bytes as one full word. Fill the rest with 0xFF, the value of erased flash.
  // The GBL parser stops at the end tag, so it never reads the padding.
  if (pending_length > 0) {
    memset(&write_buffer[pending_length], 0xFF, 4 - pending_length);
    if (!write_words(received_length - pending_length, write_buffer, 4)) {
      update_state = FW_UPDATE_STATE_IDLE;
      return FW_UPDATE_STATUS_FAILED_TO_PREPARE;
    }
    pending_length = 0;
  }

  // Write the held-back first word last. Prepare erased its page, so it needs no erase.
  if (header_held) {
    if (!write_words(0, header_word, sizeof(header_word))) {
      update_state = FW_UPDATE_STATE_IDLE;
      return FW_UPDATE_STATUS_FAILED_TO_PREPARE;
    }
    header_held = false;
  }

  return FW_UPDATE_STATUS_OK;
}

// Translate a bootloader verification error into a firmware update status
static fw_update_status_t map_verify_error(int32_t error)
{
  switch (error) {
    case BOOTLOADER_ERROR_PARSER_SIGNATURE:
    case BOOTLOADER_ERROR_PARSER_KEYERROR:
    case BOOTLOADER_ERROR_SECURITY_REJECTED:
      return FW_UPDATE_STATUS_INVALID_SIGNATURE;
    case BOOTLOADER_ERROR_PARSER_CRC:
      return FW_UPDATE_STATUS_WRONG_CHECKSUM;
    default:
      return FW_UPDATE_STATUS_INVALID_HEADER;
  }
}

// Verify the file in the slot, including its signature.
// This calls the bootloader API directly because zpal_bootloader_verify_image() returns only OK or FAIL.
static fw_update_status_t verify_image(void)
{
  // Set up the parser for the slot. This step doesn't read the file.
  // Its errors mean the bootloader can't verify files at all.
  int32_t result = bootloader_initVerifyImage(FW_UPDATE_SLOT_ID, verify_context, sizeof(verify_context));
  if (result != BOOTLOADER_OK) {
    return FW_UPDATE_STATUS_FIRMWARE_UPDATE_NOT_SUPPORTED;
  }

  // Parse the file one block per call, which also checks its signature.
  // Feed the watchdog between calls because a 150 KB file takes about 3.3 s.
  do {
    zpal_feed_watchdog();
    result = bootloader_continueVerifyImage(verify_context, NULL);
  } while (result == BOOTLOADER_ERROR_PARSE_CONTINUE);

  if (result != BOOTLOADER_ERROR_PARSE_SUCCESS) {
    return map_verify_error(result);
  }
  return FW_UPDATE_STATUS_OK;
}

// Check that the verified file is something the bootloader can install for `target`.
// Call only after verify_image() succeeded.
static fw_update_status_t check_contents(uint8_t target)
{
  const staged_image_properties_t *image = (const staged_image_properties_t *)verify_context;

  // Make sure the parser context still has the layout of `staged_image_properties_t`.
  // Its values must match what the public bootloader API reports for the same file.
  ApplicationData_t app_info;
  uint32_t bootloader_version = 0;
  if (bootloader_getImageInfo(FW_UPDATE_SLOT_ID, &app_info, &bootloader_version) != BOOTLOADER_OK) {
    return FW_UPDATE_STATUS_INVALID_HEADER;
  }
  bool has_app = image->contents & BTL_IMAGE_CONTENT_APPLICATION;
  bool has_bootloader = image->contents & BTL_IMAGE_CONTENT_BOOTLOADER;
  bool parser_finished = image->imageCompleted && image->imageVerified;
  bool same_bootloader_version = (has_bootloader ? image->bootloaderVersion : 0) == bootloader_version;
  bool same_app_info = !has_app || memcmp(&image->application, &app_info, sizeof(app_info)) == 0;
  if (!parser_finished || !same_bootloader_version || !same_app_info) {
    return FW_UPDATE_STATUS_INVALID_HEADER;
  }

  // Refuse SE upgrades. The bootloader unpacks them inside the application area.
  if (image->contents & BTL_IMAGE_CONTENT_SE) {
    return FW_UPDATE_STATUS_UNSUPPORTED_TARGET;
  }

  // Match the file's contents against the target
  switch (target) {
    case FW_UPDATE_TARGET_FIRMWARE:
      return (has_app && !has_bootloader) ? FW_UPDATE_STATUS_OK : FW_UPDATE_STATUS_UNSUPPORTED_TARGET;
    case FW_UPDATE_TARGET_BOOTLOADER:
      if (!has_bootloader) {
        return FW_UPDATE_STATUS_UNSUPPORTED_TARGET;
      }
      // The bootloader unpacks a new bootloader inside the application area.
      // Only a file with an application installs the application again afterwards.
      return has_app ? FW_UPDATE_STATUS_OK : FW_UPDATE_STATUS_BOOTLOADER_UPDATE_NOT_SUPPORTED;
    default:
      return FW_UPDATE_STATUS_UNSUPPORTED_TARGET;
  }
}

// Make the file in the slot fail verification, so the bootloader doesn't install it.
// Erase the page that holds the start of the file, and try a second time if the erase fails.
static void invalidate_file(void)
{
  if (bootloader_eraseRawStorage(slot_address, FLASH_PAGE_SIZE) != BOOTLOADER_OK) {
    bootloader_eraseRawStorage(slot_address, FLASH_PAGE_SIZE);
  }
}

void firmware_update_init(void)
{
  BootloaderStorageSlot_t slot = { 0 };
  if (find_slot(&slot) != FW_UPDATE_STATUS_OK) {
    return;
  }

  // Only Perform writes the file's first word, and the bootloader erases it after installing the file.
  // A first word that isn't erased therefore belongs to a file whose checks didn't finish.
  uint32_t first_word = 0xFFFFFFFFU;
  if (bootloader_readRawStorage(slot.address, (uint8_t *)&first_word, sizeof(first_word)) != BOOTLOADER_OK) {
    return;
  }
  if (first_word != 0xFFFFFFFFU) {
    slot_address = slot.address;
    invalidate_file();
  }
}

// Check the uploaded file, so the caller can reboot into the bootloader to install it.
// Call only in FW_UPDATE_STATE_WRITING.
static fw_update_status_t perform(uint8_t target)
{
  fw_update_status_t status = finalize_write();
  if (status != FW_UPDATE_STATUS_OK) {
    return status;
  }

  // Verify the file and check its contents
  status = verify_image();
  if (status == FW_UPDATE_STATUS_OK) {
    status = check_contents(target);
  }

  // Invalidate a refused file because the bootloader installs any valid file on its next entry
  if (status != FW_UPDATE_STATUS_OK) {
    invalidate_file();
    update_state = FW_UPDATE_STATE_IDLE;
  }

  return status;
}

// Reboot into the bootloader once the host has ACKed the Perform response and callback, or after FW_UPDATE_REBOOT_MAX_WAIT_MS
static void reboot_timer_callback(__attribute__((unused)) SSwTimer *timer)
{
  // Check again later while a frame still waits for its ACK.
  // A frame stops waiting once the host ACKed it or all retransmissions failed.
  if (IsSerialTransmitPending() && (reboot_wait_ms < FW_UPDATE_REBOOT_MAX_WAIT_MS)) {
    reboot_wait_ms += FW_UPDATE_REBOOT_POLL_MS;
    TimerStart(&reboot_timer, FW_UPDATE_REBOOT_POLL_MS);
    return;
  }

  comm_interface_wait_transmit_done();

  // Reboot through the protocol like FUNC_ID_AUTO_PROGRAMMING, because it first writes the buffered route cache to NVM
  const SZwaveCommandPackage command = { .eCommandType = EZWAVECOMMANDTYPE_BOOTLOADER_REBOOT };
  if (QueueNotifyingSendToBack(ZAF_getZwCommandQueue(), (const uint8_t *)&command, 0) != EQUEUENOTIFYING_STATUS_SUCCESS) {
    // Reboot directly if the command can't be queued, so the controller doesn't stay in FW_UPDATE_STATE_REBOOTING
    zpal_bootloader_reboot_and_install();
  }
}

// Start waiting for the reboot into the bootloader. Prepare already registered the timer.
static void schedule_reboot(void)
{
  update_state = FW_UPDATE_STATE_REBOOTING;

  // Check the callback queue one poll interval from now
  reboot_wait_ms = 0;
  TimerStart(&reboot_timer, FW_UPDATE_REBOOT_POLL_MS);
}

ZW_ADD_CMD(FUNC_ID_FIRMWARE_UPDATE)
{
  const uint8_t length = frame_payload_len(frame);
  const uint8_t *payload = frame->payload;

  if (length < 1) {
    reject(FW_UPDATE_STATUS_NOT_SUPPORTED);
    return;
  }

  const uint8_t sub_command = payload[0];

  // Reject every request while the reboot is pending
  if (update_state == FW_UPDATE_STATE_REBOOTING) {
    reject(sub_command);
    return;
  }

  // Parse the frame for each sub-command. Frames with the wrong length or state are rejected below.
  // So are requests whose callback doesn't fit into the callback queue, because an accepted request must report its result.
  // A valid frame gets its response right away and the result in the callback once it is handled.
  switch (sub_command) {
    case FW_UPDATE_CMD_PREPARE:
    {
      if (length != 2 || !callback_fits(payload[1])) {
        break;
      }
      accept(sub_command);
      const fw_update_status_t status = prepare();
      report(payload[1], status);
      return;
    }

    case FW_UPDATE_CMD_WRITE:
    {
      if (length < FW_UPDATE_WRITE_HEADER_LEN + 1) {
        break;
      }
      const uint32_t offset = ((uint32_t)payload[1] << 24) | ((uint32_t)payload[2] << 16)
                              | ((uint32_t)payload[3] << 8) | payload[4];
      const uint16_t data_length = (uint16_t)((payload[5] << 8) | payload[6]);
      if (length != FW_UPDATE_WRITE_HEADER_LEN + data_length + 1) {
        break;
      }
      // Write needs a successful Prepare first
      if (update_state != FW_UPDATE_STATE_WRITING) {
        break;
      }

      const uint8_t session_id = payload[FW_UPDATE_WRITE_HEADER_LEN + data_length];
      if (!callback_fits(session_id)) {
        break;
      }
      accept(sub_command);
      const fw_update_status_t status = write_chunk(offset, &payload[FW_UPDATE_WRITE_HEADER_LEN], data_length);
      report(session_id, status);
      return;
    }

    case FW_UPDATE_CMD_PERFORM:
    {
      if (length != 3) {
        break;
      }

      // Perform needs a successful Prepare first
      if (update_state != FW_UPDATE_STATE_WRITING || !callback_fits(payload[2])) {
        break;
      }

      accept(sub_command);
      const fw_update_status_t status = perform(payload[1]);
      report(payload[2], status);
      if (status == FW_UPDATE_STATUS_OK) {
        schedule_reboot();
      }
      return;
    }

    default:
      // Every defined sub-command ends with the session ID, so unknown ones are assumed to as well
      if (length >= 2 && callback_fits(payload[length - 1])) {
        accept(sub_command);
        report(payload[length - 1], FW_UPDATE_STATUS_NOT_SUPPORTED);
        return;
      }
      break;
  }

  reject(sub_command);
}
