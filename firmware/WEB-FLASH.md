# Web flash the reTerminal Sticky

1. Download [`sticky-meetings-merged.bin`](sticky-meetings-merged.bin). In Chrome or Edge, open [Seeed's Sticky firmware page](https://www.seeedstudio.com/sticky/playground/official-firmware/) and use the custom **Merged firmware file (.bin)** option. Connect the Sticky with a USB-C data cable, select its CH343P serial port, and flash the merged file at address **0x0**. Flashing replaces the existing firmware.
2. Copy `sticky-meetings.conf.example` to the root of the FAT32 microSD card and name it `sticky-meetings.conf`. Open it in a plain-text editor and fill in your 2.4 GHz Wi-Fi details, Unraid URL, and the `UPLOAD_TOKEN` from Unraid's `.env`. The card now holds those credentials. Keep it private.
3. For an HTTPS URL, put the site's PEM root CA certificate on the card as `sticky-root-ca.pem`. The device needs a reachable NTP server to validate certificates. Cloudflare Access service-token headers are outside this firmware's upload configuration.
4. Insert the card and restart the device so it reads the configuration. The display should show **Ready**. Press **AI / OK** and wait for the **Recording** screen and high start tone before speaking. Press again to save. The display shows **Saved to card**, then **Uploaded** once Unraid accepts the file. The Sticky's CH343P serial output at 115200 baud provides connection and upload diagnostics.

The firmware can record to the card before networking is configured. It reads network settings at boot.

If you are updating an existing Sticky Meetings installation, update the Unraid services as well and reuse the current microSD card and configuration. Press **Up** to see Unraid recordings, **Down** to see recordings on the card, or hold **Down** for all tasks. **AI / OK** selects an action, and holding it goes back. See the [recordings and tasks guide](../README.md#review-recordings-and-tasks-on-the-sticky).
