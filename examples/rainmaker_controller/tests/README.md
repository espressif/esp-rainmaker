# RainMaker Controller hardware tests

## CLI local-session slot test

Build the non-UI controller with local control enabled and connect it to the
same LAN as five online legacy local-control nodes. The script fills the four
default local HTTP slots, verifies cloud fallback while all four sessions are
active, waits for `SESSION_IDLE_S`, and verifies that the fifth node reclaims
one idle slot and uses LAN control.

```bash
python3 examples/rainmaker_controller/tests/test_cli_local_session_slots.py \
  --port /dev/cu.usbserial-XXXX \
  --node NODE_ID_1 \
  --node NODE_ID_2 \
  --node NODE_ID_3 \
  --node NODE_ID_4 \
  --node NODE_ID_5
```

Use `--idle-seconds` only when the firmware was built with a different test
idle timeout. The production default is 180 seconds. The test is intentionally
not a normal CI job because it requires five claimed devices on one LAN. It is
fully automated once the controller UART and node IDs are supplied.
