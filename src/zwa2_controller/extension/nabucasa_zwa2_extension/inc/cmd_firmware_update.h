#ifndef CMD_FIRMWARE_UPDATE_H_
#define CMD_FIRMWARE_UPDATE_H_

/**
 * Erase a file that a reset during Perform left complete in the bootloader's storage slot.
 * Call once at startup.
 */
void firmware_update_init(void);

#endif /* CMD_FIRMWARE_UPDATE_H_ */
