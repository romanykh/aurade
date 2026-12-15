#ifndef AURA_PW_CAMERA_H
#define AURA_PW_CAMERA_H

#include <stdbool.h>
#include <stddef.h>

/* Initialize native PipeWire virtual camera ("Aura Connect Camera"). */
bool pw_camera_init(void);

/* Push a decoded RGB24 frame (width * height * 3 bytes) to the PipeWire camera. */
void pw_camera_push_rgb(const unsigned char *rgb, int width, int height);

/* Set output rotation in degrees (0, 90, 180, 270). */
void pw_camera_set_rotation(int degrees);

/* Tear down the PipeWire virtual camera. */
void pw_camera_shutdown(void);

#endif /* AURA_PW_CAMERA_H */
