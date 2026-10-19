# What the data showed, and what it cannot show

Source: NYC 311 service requests created 2025-10-01 to 2026-09-30, 3,963,896 requests (3,959,991 in
the five boroughs). Reproduce with `python analysis/findings.py data/raw/*.csv`.

## The question

Median time-to-close looks very different by borough:

| Borough | Requests | Median hours to close (all complaints) |
|---|---:|---:|
| Queens | 967,107 | 4.8 |
| Brooklyn | 1,211,735 | 8.1 |
| Bronx | 850,465 | 10.0 |
| Manhattan | 769,554 | 12.4 |
| Staten Island | 161,130 | 13.1 |

Is Queens simply faster at resolving requests?

## What the data shows

**Most of that pattern is complaint mix, not speed.**

- Which agency handles a request matters far more than which borough it came from. Median time to
  close: NYPD 1.4 h, DEP 21.9 h, DSNY 38.9 h, DOT 49.9 h, HPD 97.3 h, DOHMH 215.8 h.
- Illegal Parking, an NYPD complaint that closes in about an hour, is 19.8% of Brooklyn's requests and
  19.7% of Queens', but only 9.2% of Manhattan's and 10.8% of the Bronx's. A borough with more
  parking complaints gets a lower overall median regardless of how any agency performs.
- Within a single complaint type the boroughs look much more alike for the fast NYPD types (Illegal
  Parking medians range 1.0 to 1.7 h across boroughs), and **the ordering reverses for slower
  complaints**: for heat and hot water, the Bronx (36.1 h) and Staten Island (37.9 h) have the lowest
  medians while Brooklyn (48.0 h) and Queens (48.1 h) have the highest.

Classic example of a mix effect: a borough can look best overall while being no better, or worse,
within the categories that take longest.

## What it cannot show

- **"Closed" is not "resolved".** The data records when an agency closed the request, including closing
  it because a complaint was a duplicate or no violation was found. Agencies close requests under
  different practices.
- **Reporting behavior differs.** Who files what, and how often, varies by neighborhood and by how
  easy filing is, so request counts are not a measure of need.
- **No adjustment is attempted here.** The within-complaint-type medians above are descriptive. They do
  not control for building age, severity, or time of year, so they are not evidence about which borough's
  agencies perform better.
- **One year, one city.** Nothing here says the pattern holds in other years.

## Why it is in this repository

The scan tool computes the headline medians in seconds, but the aggregate alone would have led to
the wrong reading. The check above is exactly what the aggregate cannot do by itself.
