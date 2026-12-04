# Battery and switch wiring

The base model can be USB powered without a battery or switch. For portable use, use only the documented two-pin BAT input of the compatible JC2432W328C board.

- Battery positive (red) → center switch prong 2 (common).
- Outer prong 3 → positive wire on the existing BAT plug.
- Battery negative (black) → negative wire on the same BAT plug, directly.
- Outer prong 1 stays disconnected; insulate it.

```text
                     3-prong slide switch
                       1     2     3
                       x     |     |
                             |     +---------------------- BAT+
Battery + -------------------+                             } BAT plug
Battery - ------------------------------------------------ BAT-
```

The diagram shows logical wiring, not verified connector pin order. Disconnect USB and battery before soldering. Prepare and insulate a harness separately from the cell; never solder on the battery pouch. Verify switch continuity, polarity and absence of shorts with a multimeter. Only then insert the single two-pin plug into the BAT socket and test with USB unplugged. The board's BAT button may be required to start the display.

Charging is not assumed: confirm onboard charging support, cell compatibility, charge current and switch position from documentation for your exact board. Switching off can disconnect the battery from its charger. If charging support cannot be confirmed, disconnect the battery and use a compatible dedicated charger. Do not connect the cell to a 5 V or 3.3 V header. The separate charger and gauge build is outside this release.

## Wiring illustration

![Base model battery and switch wiring](Wiring.png)

[Open the full-size wiring diagram](Wiring.png).
