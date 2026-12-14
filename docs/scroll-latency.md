# Measuring a first scroll after idle

Use the [offline Safari page](../tests/scroll.html) in the guest. Keep the
display mode, RAM, CPU count and refresh rate fixed. The counter updates
on movement, so a wheel event at the top edge can leave the display still.

## Repeat a pair

1. For individual steps, put `HV_SCROLL_TRACE=2` in the iPad app's
   `Documents/henge-env.txt` before starting the Mac. The default of 1
   prints summaries. Keep any unrelated settings.
2. Launch Henge with [Autopilot](../ios/Henge/Autopilot.swift) enabled.
   Open the page in Safari, bring it to the front and put the pointer
   over a row. Check which direction takes you down the page.
3. Append the following complete lines to `Documents/henge-autopilot.txt`.
   The example uses a 2420 × 1668 guest. Adjust the click position to
   stay inside the page. Repeat in both orders, with and without a click.

```text
log idle and repeat
wait 3.15
wheel -1
wait 0.30
wheel -1
log click then repeat
wait 3.15
click 800 520
wheel -1
wait 0.30
wheel -1
wait 2.45
```

For controls, scroll up at the top edge and send `hwheel 1` on this
vertical page. Leave over two seconds between controls so a later
movement cannot supply the first frame. Each command sends one step
through the normal pointer queue and virtio mouse after hardware
normalization. A horizontal wheel report tests the virtual mouse.
Trackpad gestures use a separate path.

Collect the native log, remove the trace override and clear the test
commands. The optional `pause` command requests a save. Wait for the
saved-state confirmation before quitting.

## Read the native log

* `scroll-wheel` accounts for delivered, skipped and pending steps in
  each two-second capture. Summaries give the sample count, median,
  p95, maximum and count over 250 ms. Check the sample counts before
  comparing times. Several steps can share a frame.
* `wheel-step` reports milliseconds from input to delivery, then from
  delivery to the next guest swap, commit and presentation. A swap can
  be replaced before commit. `matched-swap` belongs to the drawable in
  `frame`. Only that drawable can supply `shown`. A value of −1 means
  unavailable. A missing or zero timestamp leaves visibility unknown.
* `wheel-guest` counts existing non-idle guest CPU samples between delivery
  and the next swap. The default trace includes the first long wait for
  each swap. Detailed traces include every matched step. Compiler or
  WindowServer samples show concurrent activity. They do not measure
  elapsed time. Host Metal compilation is accounted for separately.
* A later swap can have unrelated content. Verify page movement with
  the counter before attributing a delay to scrolling. Compare the first
  change after login with a second launch and with an immediate repeat.

## Distinguish cold drawing from input delay

Start each trial from the same saved desktop. Compare a first wheel
step with an equivalent timer-driven redraw before any input. If both
stall after drawing finishes, check the guest CPU samples during the
wait. Compare a second launch of the same app with a different app
running identical drawing code. Run both orders.

Use real macOS app bundles with distinct identifiers for this control.
In the macOS 15 lab, two unbundled executables appeared to share the
benefit of preparing graphics pipelines. Preparing them in a separate
packaged Helper still left the target app compiling on its first redraw.
