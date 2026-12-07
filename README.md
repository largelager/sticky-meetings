# Sticky Meetings

Press the **AI / OK** button on a Seeed Studio reTerminal Sticky to start a recording. Press it again to finish. The Sticky saves mono WAV audio to microSD and uploads it to your Unraid server when it can connect. Unraid runs faster-whisper for transcription and Ollama for meeting notes, using your NVIDIA GPU for both. The web dashboard provides the recording, timestamped transcript, summary, decisions, and proposed task assignments with supporting quotes.

Provide a named owner during the meeting, for example, “Maya will send the budget on Friday.” The default model uses explicitly named owners and spoken dates. It leaves ambiguous tasks unassigned. Assignments appear in the meeting dashboard for review.

## Set up Unraid

### Install with one command

Extract the project onto Unraid, open the Unraid terminal in that folder, and run:

```sh
bash install-unraid.sh
```

The installer requires a running Docker service and the Unraid Nvidia-Driver plugin. It checks for both before installing, adds a local Docker Compose binary if needed, creates credentials, starts the containers, downloads the two models, and verifies the dashboard and GPU. The first run needs internet access for Docker images and model downloads.

The installer binds to the LAN IPv4 address on port `8765` and stores files under `/mnt/user/appdata/sticky-meetings`. Use `--lan-ip`, `--port`, or `--install-dir` to choose a different installation location or listener. The default HTTP connection is for a trusted LAN. Rerunning preserves the installed `.env`, recordings, and credentials.

Open the printed dashboard URL and sign in as `meetings`. Find the generated password under `DASHBOARD_PASSWORD` in the installation's `.env`. The installer also creates a `sticky-meetings.conf` with the correct URL and upload token. Enter your Wi-Fi details and copy it to the root of the Sticky's microSD card.

To manage the stack later, open the installation directory in the Unraid terminal and run `bash compose-unraid.sh ps`, `bash compose-unraid.sh logs`, or `bash compose-unraid.sh stop`. To change the existing bind address, port, or models, edit the installed `.env` and rerun the installer. Update the Sticky's configuration if the URL or upload token changes.

### Manual setup

1. Enable Docker and install the **Nvidia-Driver** plugin from Unraid Apps. Confirm the GPU appears in the plugin settings and in `nvidia-smi` on the host. Install Docker Compose if your Unraid setup does not already provide it. [Unraid NVIDIA setup](https://docs.unraid.net/guides/frigate-on-unraid/)
2. Copy this project to Unraid and open a terminal in the project directory.
3. Make an environment file and generate two different secrets. Put the first in `UPLOAD_TOKEN` and the second in `DASHBOARD_PASSWORD`.

   ```sh
   cp .env.example .env
   chmod 600 .env
   openssl rand -hex 32
   openssl rand -hex 32
   ```

4. Set `BIND_IP` to Unraid's LAN IP for direct access on a trusted private Wi-Fi network. Use the configured port, which defaults to 8765. Plain HTTP carries audio and credentials in cleartext. For encrypted access, keep the listener private behind a local HTTPS reverse proxy, configure its request limit to at least **461 MB**, and set its upload timeout for large files. Keep the service off the public internet.
5. Start the services and download the model. The first transcription also downloads the Whisper model, so allow outbound access for setup.

   ```sh
   docker compose up -d --build
   docker compose exec ollama ollama pull qwen2.5:3b
   docker compose exec meetings nvidia-smi
   docker compose exec ollama nvidia-smi
   ```

6. Open the service URL in a browser. Sign in as `meetings` with `DASHBOARD_PASSWORD`.

The defaults use Whisper `small` and Ollama `qwen2.5:3b`. Use `WHISPER_MODEL=base` or pull and set a smaller Ollama model if VRAM is limited. The service transcribes one meeting at a time, releases Whisper before starting Ollama, and asks Ollama to unload the model after each request. Recordings and outputs persist under `MEETINGS_DATA` until removed. Model caching also uses that volume.

## Flash the Sticky

Use the [web flash guide](firmware/WEB-FLASH.md) if you have the merged firmware binary. It covers putting the Wi-Fi and upload settings on the microSD card. The steps below are for compiling and flashing from Arduino IDE.

1. Insert a FAT32 microSD card and connect the **reTerminal Sticky** over a USB-C data cable. Save anything you need from the device before flashing because the sketch replaces the existing firmware.
2. Follow Seeed's Arduino setup. Use **ESP32 by Espressif Systems 3.x**, install **Seeed_GFX2**, choose **XIAO_ESP32S3**, enable **OPI PSRAM**, disable **USB CDC On Boot**, and select the **CH343P** serial port. The tested Seeed_GFX2 revision is `e1b4dc840f21cc715948857414408cf7ec89fc11`. [Seeed Arduino setup](https://www.seeedstudio.com/sticky/docs/en/device-guide/arduino-basics/)
3. Copy `firmware/StickyMeetings/config.example.h` to `firmware/StickyMeetings/config.h`. Enter your 2.4 GHz Wi-Fi details, Unraid URL without a trailing slash, and the upload token from `.env`. For HTTPS, set the matching PEM root CA and an NTP host the device can reach. Keep `config.h` private.
4. Open `firmware/StickyMeetings/StickyMeetings.ino` in Arduino IDE, verify, and upload. Open the serial monitor at 115200 baud for recording and upload messages.
5. Press **AI / OK**, wait for the high start tone, and speak. Press again and listen for the lower save tone. A short high tone after saving signals that the server accepted the recording. A long low tone signals a local error.

The e-paper display shows recording, saved, and uploaded states. At the start, wait for the high tone after the screen refresh before speaking. Keep the Sticky powered during recording, with USB power for long sessions. Each recording is capped at four hours and uses about 115 MB per hour. The recorder retries queued audio roughly every 15 seconds while idle. Wait for an active upload to finish before starting another recording. Power loss or a storage error during capture can leave a `.part` file on the card. Completed WAV files stay on the card until Unraid acknowledges receipt. If a pending WAV repeatedly fails, check the HTTP status on the serial monitor and keep a copy before moving it out of the queue.

### Review recordings and tasks on the Sticky

Tap **Record** or **Stop** to capture a meeting. From the home screen:

- Tap **Meetings** to browse recordings on Unraid, newest first. Tap **Actions** for the selected recording's summary, tasks, status refresh, or deletion.
- Tap **On card** to browse recordings still on the microSD card, including incomplete files. This view works without Wi-Fi.
- Tap **All tasks** to browse action items from every processed meeting. Tap **Complete** or **Reopen** to update the task. Unraid saves that state and shows it on the web dashboard.

Tap **Previous**, **Next**, or **Back** to navigate. On the confirmation screen, tap **Delete** to permanently remove the recording or **Cancel** to return. Deleting an Unraid recording removes its audio, transcript, notes, and task states. A meeting being processed can be deleted after processing finishes. Deleting a card recording removes that local file. Automatic uploads resume when you return home.

The physical controls still work. From home, **Up** opens Meetings, **Down** opens On card, and holding **Down** opens All tasks. Press **AI / OK** to record or select an action, and hold it to go back.

If your installed Unraid version already supports recording status, summaries, deletion, and task completion on the Sticky, the touchscreen update only needs the new firmware. For older Unraid installations, rerun `bash install-unraid.sh` with your existing install directory. If you installed manually, update the source in your existing project directory and run `docker compose up -d --build` there. Reuse your existing microSD card and `sticky-meetings.conf` when reflashing. Update the upload token on the card only if the token on the server changes, for example when switching to a new Unraid installation.

## Test without the Sticky

Upload a 16 kHz single-channel 16-bit PCM WAV using the same API as the device. Set `MEETINGS_URL` to your server URL and export the upload token in your shell.

```sh
ffmpeg -i sample.m4a -ac 1 -ar 16000 -c:a pcm_s16le -fflags +bitexact sample.wav
recording_id=$(openssl rand -hex 16)
curl --fail-with-body -X PUT -H "Authorization: Bearer $UPLOAD_TOKEN" \
  -H 'Content-Type: audio/wav' --upload-file sample.wav \
  "$MEETINGS_URL/api/recordings/$recording_id"
```

Open the dashboard and refresh the meeting page until processing completes. A failed job can be retried on its meeting page after the underlying problem is fixed. If the transcript already finished, the retry uses it again. Check logs with `docker compose logs meetings ollama`.

[Sticky microphone](https://www.seeedstudio.com/sticky/docs/en/device-guide/arduino-interaction/) · [Sticky button and microSD wiring](https://www.seeedstudio.com/sticky/docs/en/device-guide/arduino-peripherals/) · [faster-whisper GPU requirements](https://github.com/SYSTRAN/faster-whisper#gpu) · [Ollama structured outputs](https://docs.ollama.com/capabilities/structured-outputs)
