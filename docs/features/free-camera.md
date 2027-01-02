# Free camera

The free camera flies through the scene on its own. It starts where the game's camera is, and the game's camera no longer moves it after that. The game keeps running and keeps drawing from its own camera.

Its controls, options and files are those of Remix Plus, so a configuration, saved positions and camera paths carry over in both directions.

## Using it

Press **Ctrl + Alt + C**, or open the Remix menu (Alt + X) and press **Open Camera Window** under **Free Camera** on the Diagnostics tab. Press **Start Free Camera** in the window.

| Control | Action |
|---|---|
| Mouse | Look around |
| W, S | Move forward and back |
| A, D | Move left and right |
| E, Q | Move up and down |
| Mouse wheel | Change the movement speed |
| Left Shift (hold) | Move four times as fast |
| C (hold) | Move at a quarter of the speed |
| I, K | Look up and down |
| J, L | Look left and right |
| U, O | Lean left and right |
| R | Level the horizon |
| Home | Jump to the game's camera |
| N | Add a key to the camera path |
| P | Play or stop the camera path |
| M | Start or stop recording your movement as a path |
| H | Hide everything that Remix draws over the picture, or bring it back |
| Middle mouse button | Switch between moving the camera and playing the game |
| Ctrl + Alt + C | Open or close the camera window |
| Right mouse button (hold), while the window or the menu is open | Look around |

Every key can be changed under **Keys** on the window's Move tab. The list warns when a key also does something else in Remix. The shortcuts of the menu, the screenshot and the scene capture act first, so the camera does not move while you take a picture.

### The camera window

The camera window holds all controls of the free camera. It can be moved and resized; after a restart of the game it is at its first place again. Opening it hides the Remix menu.

- **Show Remix Menu** opens the Remix menu beside the window, and **Hide Remix Menu** closes it again.
- **Close** closes the window. The free camera stays on, and the mouse turns the camera without a held button.
- **Play the Game** closes the window and gives the keyboard and mouse to the game. The middle mouse button brings both back.

With the window open, the keys still move the camera, except while you type in a text field. Hold the right mouse button outside of the window to look around. The cursor comes back to where it was when you release the button. The mouse wheel changes the speed when the cursor is outside of the window.

Who gets the cursor, the keyboard and the mouse:

| What is open | Cursor | Keyboard and mouse |
|---|---|---|
| The window, the menu, or both | Shown, and hidden only while the right mouse button turns the camera | Remix, and the camera's keys while it is on |
| Neither, and you are moving the camera | Hidden | The camera |
| Neither, and you are playing the game, or the camera is off or locked | The game decides | The game |

The menu hotkey (Alt + X) opens and closes the menu as always, and the window stays as it is. The window is always closed when the game starts.

### Playing the game while the camera stays

The keyboard and mouse either move the camera or play the game. The middle mouse button switches between the two, and a short note on the screen and a sentence in the menu say which one is active:

- "You are moving the camera."
- "You are playing the game. The camera stays where it is."

The window closes while you play the game, because it needs the cursor. It opens again when you switch back.

While you move the camera, Remix holds back the game's keyboard and mouse input, so the player character stands still. Whether it can do so depends on the game:

| Game | Input is held back |
|---|---|
| Games in a window that Remix made, which read their input through the Remix API | Yes |
| Games that made their own window | Only with **Also in Games That Own Their Window** under **Game Input** on the Move tab (`rtx.holdGameInputInNativeHosts`). It needs no restart |
| Games of the second kind that read DirectInput, buffered raw input or the state of keys directly, that share their SDL window with Remix, or whose window belongs to another process | No |

Where Remix cannot hold back the input, your keys and mouse move the camera and the player at the same time. Gamepad input is never held back.

The game also gets its input back while it draws no 3D scene, as in its main menu or on a loading screen. Close the camera window to use the game's menus.

**Hold Back Game Input While Moving the Camera** turns the hold off. **Lock the Camera in Place** holds the view still and gives the keyboard and mouse to the game.

### Movement

These settings are on the window's Move tab.

- **Keep the Horizon Level** turns the camera around the world's up direction and stops it before it looks straight up or down. Off, the camera turns around its own axes without limits, so it can loop over and fly upside down.
- **Stay at the Same Height When Moving Forward** keeps the height when the camera looks up or down.
- **Movement Smoothing** and **Turn Smoothing** set how softly the camera starts, stops and turns. 0 reacts at once.
- **Follow the Game Camera's Movement** moves the camera along with a walking character. It keeps its own view direction.
- **Glide Back to the Game Camera** moves the view back over up to 3 seconds when the free camera is turned off. With 0, it cuts back.
- **Jump to Game Camera** moves the free camera to where the game's camera is now and levels the horizon.
- **World Up Direction** tells the free camera which way is up. Change it when turning left and right tilts the horizon.

### Gamepad

**Move the Camera With a Gamepad** under **Gamepad** on the Move tab is off by default. The keyboard and mouse keep working beside it.

| Control | Action |
|---|---|
| Left stick | Move |
| Right stick | Look around |
| Right trigger, left trigger | Move up and down |
| Shoulder buttons | Lean |
| D-pad up, down | Move faster and slower |
| D-pad right, left | Zoom in and out |

The gamepad only moves the camera while you are moving the camera, not while you play the game. Remix cannot hold back a gamepad's input from the game, so the player character may move at the same time. It works with gamepads that Windows or Wine offer through XInput, and on Linux and macOS with those that SDL knows.

### Saved positions

**Saved Positions** on the Move tab keeps places with their view direction and lens. Type a name and press **Save This Position**. Each position has its buttons:

- **Jump** moves the camera there at once.
- **Glide** moves it there in a straight line over the **Glide Time**. Moving the camera with the keys stops the glide.
- **Delete** removes it. **Bring Back** restores the last one that you deleted.

Click a name to change it. The positions are in the file `Saved Positions.txt`, so they are still there after a restart. It lies in `openremix/CameraPaths`, beside the profiles (`REMIX_CONFIG_DIR` moves both), as the camera paths do. `rtx.freeCam.folder` names another folder; a relative one starts at the game's executable. Without it, files that Remix Plus left in `CameraPaths` beside the executable are found too. A change to one of those is saved in the new folder, and the old file stays as it is.

### Camera paths

The **Path** tab moves the camera through keys. A key holds a time, a place, a view direction and a lens.

To make a path, move the camera to where it starts and press N or **Add a Key Here**. Move on and add more keys. Each new key comes three seconds after the last one, which **Seconds Between New Keys** changes. Press P or **Play** to watch it. While a path plays, the keys and the mouse do not move the camera.

**Record My Movement as a Path**, or M, turns the way you move the camera into a path. It keeps only the keys that the movement needs. A recording can last up to 10 minutes. This is no video recording.

The timeline shows the keys and a red marker for the current time:

| Action | Result |
|---|---|
| Drag next to the keys | The camera moves along the path |
| Click a key | Selects it |
| Double-click a key | The camera goes there |
| Drag a key | Changes its time |
| Shift + drag a key | Moves all later keys along |
| Mouse wheel | Shows more or less time |
| Shift + mouse wheel | Shows an earlier or later part |
| Ctrl + Z, Ctrl + Y | Undo and redo |

A new key goes to the red marker. With the marker at the end, the path gets longer. With the marker in the middle, the key goes between its neighbors.

The selected key can be changed:

- **Set to Current View** gives it the place, view direction and lens that the camera has now.
- **The Camera Comes Here** sets the way from the key before: on a smooth curve, in a straight line, or with a cut. With a cut, the camera waits at the key before and then jumps.
- **Slow Down Here** lets the camera come to rest at the key.
- Its name, time, field of view and position can be typed. Ctrl + click on a slider to type a number.

These settings change the whole path:

- **Length** makes it faster or slower. **Playback Speed** only changes how it plays now.
- **Move at One Speed** keeps the speed the same from start to end, however the keys are spread. The times of the keys then follow from their places, so keys cannot be dragged.
- **Start Slowly** and **End Slowly** let the camera speed up and slow down at the ends.
- **Repeat** plays it again and again. When the last key has the same view as the first one, it repeats without a jump. A button adds such a key.

While the window is open and the path does not play, the path is drawn over the picture with a small camera at each key. It is also visible through walls. Screenshots never show it.

**Files** saves the path under a name and opens saved ones. Opening a path, starting a new one and recording replace the path that is open. **Undo** brings it back.

### Lens

The **Lens** tab sets the field of view, from 5 to 150 degrees. The number in millimeters is the matching lens of a full-frame camera. The mouse turns the camera slower while it is zoomed in.

The buttons from 14 mm to 200 mm set common lenses.

**Keep the Subject's Size While Zooming** is a dolly zoom. Type the distance to the subject. The camera then moves closer or away while you change the field of view, so the subject stays as large and the background seems to move. A camera path between two such views keeps the size only roughly. Record the zoom as a path, or add more keys, to keep it closely.

The lens settings last until the free camera is turned off. There is no depth of field here. A focus in a file from Remix Plus has no effect.

### Exact numbers

**Exact Numbers** on the Move tab shows the position in the game's world, the heading, the tilt, the lean and the field of view, and lets you type them. A number applies when you press Enter or leave the field. A heading of 0 looks along the world's x axis, and turning right adds to it.

### Guides

The **View** tab draws guides over the picture while the free camera is on: lines at the thirds, a mark in the center, frames around 90 and 80 percent of the picture, and dark areas around a picture of another shape, such as 2.39:1. The other guides follow that shape. Guides are not in screenshots, so a screenshot always shows the whole screen.

### A clean picture

Press H, or **Hide Everything From Remix** on the View tab, to hide the window, the menu, the guides, the path and all notes. The camera keeps working, and so does a path. H brings everything back, and so do opening a menu or the window and turning the camera off. While you play the game, H belongs to the game. Screenshots are clean in any case, so this is for video recording programs.

Remix cannot hide the game's own interface in general. Turn it off in the game if it offers that.

### First-person weapon and hands

**Hide the First-Person Weapon and Hands** on the View tab hides them while the free camera is on. It works for what the host draws with its view model camera; otherwise the weapon is an ordinary object of the scene.

### Starting away from the game's camera

`rtx.camera.freeCameraPosition`, `rtx.camera.freeCameraYaw` and `rtx.camera.freeCameraPitch` place the free camera at an offset from the game's camera when it starts. Flying does not change these options. If an old configuration holds an offset that you do not want, **Start and Stop** on the Move tab shows **Clear the Saved Start Offset**.

### Objects missing from the view

A game draws only what its own camera sees. What it leaves out is missing from the free view as well, unless the host keeps those objects in the scene. Raster rendering skips no hidden objects while the free camera is on.

## Settings

The free camera reads Remix Plus's names: `rtx.camera.enableFreeCamera`, `rtx.camera.lockFreeCamera`, `rtx.camera.freeCamera*`, `rtx.freeCameraSpeed`, `rtx.freeCameraTurningSpeed`, `rtx.freeCameraInvertY` and `rtx.freeCam.*`, with its defaults. They belong to the active profile, and hosts may set them with `SetConfigVariable`. `runtime/free_camera_settings.h` lists them. Three groups of Remix Plus's options do nothing here: those for depth of field, for Remix Logic and for skipping what a D3D9 game draws after the scene.

`rtx.freeCameraSpeed` is in centimetres a second. The scale of the world comes from the path tracer's scene scale, metres per game unit. A host that sets none counts as one metre per unit: the default speed is then two units a second, which is slow in a game with small units. The mouse wheel changes it.

## How it works

- `scene/free_camera_math.h`, `scene/camera_shot.h` and `scene/camera_path.h` hold the maths and the file formats, without a GPU, a window or ImGui.
- `ui/free_camera.cpp` is the camera: `readInput` once per UI frame, `update` once per rendered frame. `ui/free_camera_window.cpp` and `ui/camera_path_editor.cpp` draw it. `ui/free_camera_overlay.cpp` connects it to the Vulkan and Metal runtimes.
- `NativeResources::applyFreeCamera` (`scene/instances.cpp`) puts its view in place of the world camera's before the frame is published. The projection stays the host's, with only the lens scaled, so its depth range, jitter and handedness stay as they are. The 3D sky turns with the view and keeps its own place.
- The position is a world position in double precision. When a host moves the origin of its coordinates (`DrawSceneInstancesEXT`), the camera keeps its place in the world.
- A jump (Home, a saved position, a cut in a path, switching off without a glide) counts as a cut: the denoiser, the upscaler and the other histories start again. The radiance cache stays, because it is kept by place in the world. Turning the camera on is no jump, because it starts with the game's view.
- The camera reads the axes and the handedness from the host's view matrix each frame.
- `platform/host_input.cpp` holds back the messages of a window that the game made. It sits between SDL's window procedure and the game's. Key and button releases still reach the game, so nothing stays pressed.

Tests: `tests/scene/free_camera_math.cpp`, `tests/scene/camera_path.cpp`, `tests/scene/free_camera.cpp`, `tests/runtime/free_camera_settings.cpp` and `tests/ui/free_camera.cpp`.
