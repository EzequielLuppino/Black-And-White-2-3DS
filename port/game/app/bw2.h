#ifndef BW2_APP_H
#define BW2_APP_H

/*
 * What the 3DS program tells the game's side of the port: where its data is
 * on the SD card. main_3ds.c (libctru's headers) and start.c (the SDK's) are
 * compiled apart, because both define the basic types, so they meet here.
 */
void NitroPort_Start(const char *pakPath, const char *manifestPath, const char *savePath);

#endif // BW2_APP_H
