# Privacy review — v9.5

Static review of the original source and cleaned copy. Changes: removed an obsolete comment containing personal player names, removed COMMERCIAL from the beta heading, and replaced the serial boot message containing the MAC address with a generic ready message. No gameplay, network protocol or hardware pin changes were made.

Checked for personal names, email addresses, literal MAC addresses, Wi-Fi credentials, tokens, passwords and local user paths. Default profile name is PLAYER. The firmware still derives a device identifier from the hardware MAC at runtime for wireless functionality. ESP-NOW is unencrypted; nearby devices may receive nicknames, game state and device identifiers. Use nicknames rather than real names. This is not a comprehensive security audit.

Public GitHub profiles and commits may disclose identity. Review account and commit author settings before sharing.
