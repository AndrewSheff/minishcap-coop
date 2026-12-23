#ifndef PORT_SAVE_H
#define PORT_SAVE_H

#ifdef __cplusplus
extern "C" {
#endif

const char* Port_Save_GetActivePath(void);
int Port_Save_SetActivePath(const char* path);
int Port_Save_TryLockProfile(void);
int Port_Save_ProfileBusy(void);
/* Queue profile selection until a live game leaves its current slot. */
int Port_FileSelect_ChooseProfile(const char* path);
int Port_FileSelect_ApplyProfile(void);
int Port_Save_SaveAsProfile(const char* path);
int Port_Save_RenameProfile(const char* oldPath, const char* newPath);
int Port_Save_DeleteProfile(const char* path);
int Port_Save_ListProfiles(char (*out)[64], int max);
void Port_Save_BeginTransaction(void);
int Port_Save_EndTransaction(void);
void Port_Save_Flush(void);
/* Byte image staged for the same transaction as the 8 KiB EEPROM. */
#define PORT_COOP_PATH_SIZE 72
#define PORT_COOP_IMAGE_SIZE 18
void Port_Save_CoopPath(char out[PORT_COOP_PATH_SIZE]);
int Port_Save_StageCoop(const unsigned char image[PORT_COOP_IMAGE_SIZE]);
int Port_Save_StageRandomizer(const void* image, unsigned size);
/* File-menu failures must not be replayed by a later background flush. */
int Port_Save_StageFileEdit(void);
void Port_Save_CancelStaging(void);

#ifdef __cplusplus
}
#endif
#endif
