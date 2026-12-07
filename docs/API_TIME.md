# PUT /api/config/time

Set the start gate countdown. Updates are saved to NVS and take effect without a restart.

| Field | Type | Required | Range |
| --- | --- | --- | --- |
| `countdownSeconds` | integer | No | 3–30 seconds |
| `triggerDelta` | number | No | 0.01–2.00 V |
| `startThreshold`, `line2Threshold`, `finishThreshold` | number | No | 0.00–2.00 V |

The firmware stores the voltage fields for compatibility with older pressure sensor backups. The QS18VN6LP timing input is digital. Use the serial `sensor` command to read its state.

```sh
curl -X PUT http://192.168.4.1/api/config/time \
  -H 'Content-Type: application/json' \
  -d '{"countdownSeconds":8}'
```

The serial equivalent is `api config/time {"countdownSeconds":8}`.

A successful update returns `{"ok":true}`. An out-of-range countdown returns HTTP 400 with `{"error":"countdownSeconds must be 3-30"}`.
