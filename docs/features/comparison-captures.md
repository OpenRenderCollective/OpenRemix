# Captures for comparing settings

Aids for developers, in every build and idle until they are asked for. Request files go into the profile directory
(`REMIX_CONFIG_DIR`, else `./openremix`), are looked for every 30 presents and are deleted when served.

## The same way through a scene twice

1. Start the host with `OPENREMIX_CAMERA_LOG=<file>`: its world camera is written there, a line a frame (seconds, then
   the 16 numbers of the view matrix). Move through the scene.
2. Make a path of it: the lines wanted, without the seconds.
3. Write `<path file> <every> <hold>` to `path.request`. The camera stands at the first view for `hold` frames, then
   takes one line a frame, however long the frames take. Every `every`th frame is saved as `path/NNNN.png` (the number
   is the line, counted from 0), and `path/done.txt` is written at the end.

Two runs with different settings then show the same views. Lights and objects of the host go on moving on their own, so
hold the host's world still. Only the picture's camera follows the path: the host still culls for its own. Works for
hosts that give their camera as matrices. The path's file name has no spaces. Saving pictures slows the frames
down; a picture is left out if the one before is not done yet.

## The light before the display transform

`REMIX_PATH_LINEAR_CAPTURE=<file>` writes the linear light of frames as a PFM picture. With
`REMIX_PATH_LINEAR_ON_REQUEST=1` as well, nothing is written until the file `<file>.request` holds a number; then that
many frames in a row are written, `<file>-0.pfm` and on. With a still camera, the spread of a pixel over such a series
is its noise.
