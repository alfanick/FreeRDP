# Console RDP 0.5.2

**Dynamic Desktop follows live size changes from clients that send new pixel dimensions over RDP Display Control.** Rotate a tablet or resize a client window. After the size settles for 250 ms, Console RDP applies the new layout and sends a full frame before accepting pointer and touch input again. Repeated requests for the same size no longer delay the change.

- If the desktop refuses a valid size, Console RDP can fit the original picture into the requested area without stretching it. Pointer and touch input follow the picture and ignore the bars.
- Run `rdpctl dynamic status --json` to see which sizes the client requested, the desktop applied and the server sent. Check `layouts` for live requests and `first_frame_ms` for the time to the first repaint.

**Windows App on iPad** opened Display Control in our tests but sent no new dimensions on rotation. If the image stretches, reconnect in the desired orientation. We tested FreeRDP’s Android layout sender in a Linux harness. Windows App on Android still needs a device test.

Dynamic Desktop remains optional. Run `rdpctl dynamic yes` and connect to the extra address it prints. The regular listener keeps the desktop at its existing size.

[Dynamic Desktop guide](https://github.com/alfanick/FreeRDP/blob/console-rdp-v0.5.2/docs/console-rdp/dynamic.md#rotate-a-phone-or-tablet) · [Install Console RDP](https://alfanick.github.io/FreeRDP/#install) · [Verify packages](https://github.com/alfanick/FreeRDP/blob/console-rdp-v0.5.2/docs/console-rdp/repositories.md) · [Distribution notices](https://github.com/alfanick/FreeRDP/blob/console-rdp-v0.5.2/packaging/console-rdp/NOTICE)

Built on [FreeRDP master at `8f9b706`](https://github.com/FreeRDP/FreeRDP/tree/8f9b706b36396b012128da5f82bdd4ef53b8a658).
