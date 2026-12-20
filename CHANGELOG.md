# Changelog

Releases are git tags, and the firmware reports the tag as its version (see
[Which build is running](firmware.md#which-build-is-running)). Versions follow
[semantic versioning](https://semver.org/): a minor release adds something, a
patch release only fixes.

## v1.1.0 (2026-12-20)

### Fixed

- The frame checksum is a plain 16-bit sum of every byte before it, low byte
  first. The bridge had read it as `1 + sum(bytes 10..)`, which agrees only
  while the frame carries the old Lierda module's identity. After a cold start
  the console adopts the bridge's own MAC as its identity, and every frame
  failed the check: no ping replies, no sensor uploads. See
  [protocol.md](protocol.md#checksum).

### Added

- Settings over MQTT: `em3378d/config` takes the provisioning JSON (broker,
  credentials, NTP host, timezone). New settings are on trial until the bridge
  reaches a broker, and roll back after 120 s otherwise.
- Debugging over MQTT on `em3378d/debug`: `status`, `dump`, `tx <hex>`,
  `module-reset [ms]` and `restart`, answered on `em3378d/debug/status` and
  `em3378d/debug/log`. Off unless asked; nothing is published on a timer. See
  [firmware.md](firmware.md#debugging-over-mqtt).

### Changed

- Built with ESP-IDF 6.1.1, up from 6.0.2. Boards keep their 6.0.2 bootloader.

## v1.0.0 (2026-09-12)

The ESP32-C6 bridge in place of the Lierda module: console emulation, sensor
uploads and weather forecasts over MQTT with Home Assistant discovery, OTA over
MQTT with rollback, and the protocol notes behind it.
