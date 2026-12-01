# SanketSeva

SanketSeva is a React dashboard and ESP32 prototype for viewing sensor telemetry
and issuing actuator commands through Firebase Authentication and Realtime
Database. It is not certified life-safety equipment.

## What is included

- React, TypeScript, Vite, and Tailwind web application
- Firebase Email/Password sign-in (accounts are provisioned by an administrator)
- Firebase Realtime Database integration for one device, `gasguard-001`
- ESP32 example firmware for MQ-6, MQ-2, flame, and DHT22 sensor modules
- Firebase Hosting configuration and Realtime Database rules

The app does not currently persist its event and chart history. Those values are
held in browser memory and disappear when the page is reloaded.

## Create a new Firebase project

1. Create a new Firebase project and register a **Web app** in Project settings.
2. Enable **Email/Password** in Authentication. Do not enable anonymous access.
   Create operator accounts yourself in Firebase Console; there is no public
   sign-up in this app.
3. Create a Realtime Database. Choose its region and copy its exact database URL.
4. Create an Authentication user dedicated to the ESP32. Do not reuse an
   operator's account.
5. In Authentication, copy the operator and device users' UIDs. Keep the device
   UID for the rules setup below.
6. Copy `.env.example` to `.env.local` and fill in the values from the new
   project's Web app settings and Realtime Database page. These are public web
   app settings, not Admin SDK credentials. Never put a Firebase service-account
   key in this app.

## Configure database authorization

The checked-in rules fail closed for the ESP32 until its UID is configured.
Before deployment:

1. In `database.rules.json`, replace every
   `REPLACE_WITH_DEVICE_AUTH_UID` with the dedicated device account's Firebase
   Authentication UID. Keep `gasguard-001` consistent with the firmware.
2. In Firebase Console > Realtime Database > Data, create:

   ```text
   access
     operators
       OPERATOR_FIREBASE_UID: true
   ```

   Add one `operators` child per operator UID. Set each value to boolean `true`.
   Do not grant client write access to this allowlist; manage it from Firebase
   Console or a trusted administrative process.
3. Review the rules and test with the Firebase Local Emulator Suite or a
   non-production project before using the live project. Operators may read
   device data and write actuator commands and safety settings. The device may
   read commands/settings and publish telemetry and actuator state.

There are no broad root-level read/write grants. Do not replace these rules with
`auth != null` or public access as a troubleshooting shortcut.

## Run locally

Prerequisite: a current Node.js LTS release.

```powershell
npm ci
Copy-Item .env.example .env.local
# Edit .env.local with the new Firebase web-app values.
npm run lint
npm run build
npm run dev
```

The app will report a configuration error until the required `VITE_FIREBASE_*`
values are filled in.

## Prepare ESP32 credentials

1. Copy `firmware/credentials.example.h` to `firmware/credentials.h`.
2. Fill in the Wi-Fi details, Firebase Web API key, dedicated device account
   email/password, and exact Realtime Database URL.
3. `firmware/credentials.h` is ignored by Git. Never commit it or share the
   device account password.
4. Confirm the device ID and UID match the Firebase rules, then verify every
   sensor pin and relay polarity against the actual hardware.

The MQ sensor values are raw ADC counts, not calibrated gas concentrations.
The firmware uses `setInsecure()` for TLS, so it does not validate Firebase's
server certificate. Replace this with trusted certificate validation before
using an untrusted network. Test with actuators disconnected; use qualified
hardware review and independent certified protection for any real installation.

## Deploy Firebase Hosting and Realtime Database rules

Install/use the Firebase CLI and authenticate:

```powershell
npx firebase-tools login
npx firebase-tools use --add
```

Select the new project when prompted. Build and deploy:

```powershell
npm ci
npm run lint
npm run build
npx firebase-tools deploy --only database,hosting
```

The Hosting configuration serves `dist`, supports client-side routes, and uses
long-lived caching only for hashed assets. Add the deployed domain to Firebase
Authentication's authorized domains. For CI, configure the Firebase project and
deployment credentials as protected secrets in the hosting/CI provider; never
commit them.

## Data paths

```text
/access/operators/{uid}                  operator allowlist (console-managed)
/devices/gasguard-001/sensors/{sensor}    ESP32 telemetry
/devices/gasguard-001/actuators/{name}    requested/reported actuator state
/devices/gasguard-001/commands/{name}     web-issued command metadata
/devices/gasguard-001/safety              operator thresholds and cutoff settings
```

The current command flow considers a successful Realtime Database write
successful; it does not provide a separate hardware acknowledgement that a
physical relay changed state. Do not treat the dashboard as the only safety
mechanism.
