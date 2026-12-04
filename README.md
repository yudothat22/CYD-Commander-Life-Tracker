# CYD Commander Life Tracker

A DIY wireless Magic: The Gathering Commander life tracker using the JC2432W328C 2.8-inch capacitive Cheap Yellow Display (CYD).

An affordable, customizable alternative to dedicated life counters. Run it directly over USB or build a portable version using a battery and slide switch.

**Base Model v1.0 | Firmware v9.5**

## Features

- Solo and multiplayer games for up to six players
- Custom player names, colors and brightness
- Life, commander damage, poison and commander tax tracking
- Wireless ESP-NOW synchronization
- Saved pods and game resume

## Build your own

1. [Parts list](docs/Parts.md)
2. [Install the firmware](docs/Installation.md) and test using USB
3. [Print the case, lid and required button set](3d-print/README.md)
4. [Connect the battery and switch](docs/Battery-and-Switch.md), if desired

Use the same v9.5 firmware on every counter. This basic model does not include an external charging port or battery percentage monitoring.

## Downloads

- [Firmware v9.5 (.ino)](firmware/Commander_Counter_v9_5/Commander_Counter_v9_5.ino)
- [Case STL](3d-print/STL/Case.stl)
- [Lid STL](3d-print/STL/Lid.stl)
- [Button Set STL](3d-print/STL/Button-Set.stl)
- [Wiring illustration](docs/Wiring.png)

All three print files are standard STL files and can be opened in Bambu Studio or other compatible slicers.

The published v9.5 firmware is a privacy-cleaned copy of the original; gameplay and hardware configuration are unchanged. Compile and test it on your display before assembly. Verify battery connector polarity, charging support and hardware compatibility before connecting a battery.

This is an independent fan-made project and is not affiliated with Wizards of the Coast.
