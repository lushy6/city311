#!/usr/bin/env bash
# Download NYC 311 service requests one month at a time from NYC Open Data (Socrata).
# Usage: scripts/download_311.sh [first_month] [last_month]   (YYYY-MM, inclusive)
# Defaults to the one-year window 2025-10 .. 2026-09. Existing, complete months are skipped.
set -euo pipefail

FIRST="${1:-2025-10}"
LAST="${2:-2026-09}"
OUT="$(dirname "$0")/../data/raw"
URL="https://data.cityofnewyork.us/resource/erm2-nwe9.csv"
mkdir -p "$OUT"

next_month() { date -d "$1-01 +1 month" +%Y-%m; }

month="$FIRST"
while true; do
  after="$(next_month "$month")"
  file="$OUT/$month.csv"
  if [ -s "$file" ] && [ ! -e "$file.part" ]; then
    echo "skip $month (exists)"
  else
    echo "download $month"
    curl -sS --fail --max-time 1800 --get "$URL" \
      --data-urlencode '$limit=1000000' \
      --data-urlencode '$order=unique_key' \
      --data-urlencode "\$where=created_date >= '$month-01T00:00:00' AND created_date < '$after-01T00:00:00'" \
      -o "$file.part"
    mv "$file.part" "$file"
    echo "done $month: $(wc -c < "$file") bytes"
  fi
  [ "$month" = "$LAST" ] && break
  month="$after"
done
