# Local two-player co-op

Co-op is off by default. In **F8 → Co-op**, enable **Allow player 2**.
Choose separate hearts (the default) or shared hearts before joining.
Console-Parity blocks new joins. When player one can move, press a movement
or action button on the second controller or use the keyboard.

| Action | Player two keyboard |
| --- | --- |
| Move up, left, down, right | I, J, K, L |
| A, B | O, U |
| R, L | H, Y |
| Inventory | N |

By default, the first gamepad controls player one and the second controls
player two. If player one uses the keyboard, assign the first gamepad to
player two in the Co-op tab and restart. The tab also lists active bindings.
Player one has priority when both players bind the same key.

The players share one screen, story progress, inventory and ammunition.
Each player chooses their own A/B items. Player one leads room transitions.
Some scripted sequences temporarily hide the partner. To return to solo,
disable **Allow player 2** and reload the file. The current partner keeps
control until the game ends or the file is reloaded.

## Saving

Use the in-game save menu for story progress. The original `.sav` format
stays the same. A companion `.coop` file stores player two's participation,
equipment and health for each slot. Back up the two files together. Enabling
co-op before loading a paired slot brings player two back automatically.

Co-op has a separate set of quicksaves, scoped to the profile, region and
randomizer seed. The original solo v7 slots remain available in solo mode.
To use F6 after a restart, return to the same room with matching objects.
A slot marked **Memory only** lasts until exit and leaves the previous disk
snapshot intact. Close shared dialogue before using quicksaves or practice
points.

## Short play checks

1. On a disposable save, leave co-op disabled. Press I during play and
   confirm that no partner joins. Enable co-op and press I again.
2. Open player two's inventory with N. Equip an item, close the menu and
   verify that player one's buttons still show their original items.
3. Save in-game, return to the title and reload with co-op enabled. Check
   both equipment pairs. Disable co-op, reload and verify solo control.
4. Save a solo snapshot with F5. Enable co-op and verify a different slot
   list in F8. Return to solo and confirm the original slot is still there.
