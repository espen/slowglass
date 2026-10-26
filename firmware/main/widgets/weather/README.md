# Weather widget

Full-bleed weather dashboard backed by the free MET Norway Locationforecast
API (no key; identifying User-Agent per their terms), with location from IP
geolocation (fallback: New York) and an hourly-detail page.

## Files

- `weather_widget.cc` — the `WidgetDef`: both pages, network-up wiring,
  HTTP registration.
- `weather_api.{h,cc}` — forecast client; registers the `weather` data
  source (45-minute default); location override storage.
- `weather_http.{h,cc}` — `/weather` page (refresh interval, location) +
  `GET/POST /api/weather`.
- `weather_renderer.{h,cc}` — the dashboard page.
- `weather_detail_renderer.{h,cc}` — hourly detail page (no quick-switch
  entry; reachable programmatically).
- `weather_card.{h,cc}` — reusable weather card drawing helpers.

## Data freshness and caching

- "Now" (temperature, feels-like, icon, wind, humidity) is the forecast
  hour nearest the device clock at fetch time: from :30 onward that is the
  next hour, since MET's series starts at the top of the current hour. The
  hourly timeline starts after that entry. Falls back to the first entry
  if the clock isn't synced yet.
- The last successful forecast is persisted to NVS (`weather/snap`) and
  seeds the renderers at UI startup, so after a deep-sleep wake or reboot
  the dashboard shows the previous fetch immediately. "Waiting for weather
  data" appears only before the first-ever successful fetch.
- Renderers keep their data across page switches; a fetch landing while a
  weather page is on screen queues a re-render through the UI pump.
- IP geolocation runs once and the result is stored in NVS
  (`weather/glat|glon|gcity|gtzsec`) — one less HTTP round-trip per battery
  wake. It is re-resolved only on explicit request: the "Re-detect location"
  button on `/weather` (or `POST /api/weather {"refresh_location":true}`),
  or clearing the location override.

## Configuration

Refresh interval override: NVS `datasrc/weather` (minutes, 0 = disabled),
set from `/weather` or `POST /api/weather {"interval_min":90}` (1-1440).

Location override (wins over IP geolocation — essential behind a VPN):
NVS `weather/lat|lon|city|tzmin`, set from `http://<device>/weather` or
`POST /api/weather {"lat":59.91,"lon":10.75,"city":"Oslo","utc_offset_min":120}`
(`{"clear":true}` returns to IP mode; `utc_offset_min` drives
today/tomorrow bucketing and is prefilled from the browser's timezone).

## Platform dependencies

`widgets/widget.h`, `common/data_source.h`, `settings.h`, the rawdraw
drawing library, ESP-IDF (http client, cJSON, esp_timer).
