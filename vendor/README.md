# Library snapshots

- [sieffs](https://github.com/siemens-mobile-hacks/sieffs) — MIT. The C
  sources and headers were copied from the local working tree based on
  ce235375769fda3c035b993863f5f64337d907ac, including uncommitted driver
  updates present at the time of import.
- [node-sie-ffs](https://github.com/siemens-mobile-hacks/node-sie-ffs) — MIT.
  Source and the synthetic test image builder from
  5d5966acff5276071700c7787345d60fb4fb4e6d. This includes firmware ID limits
  and maintenance operations absent from the published 0.1.4 package.

Keep the upstream licenses in each directory. To update, replace the same
source trees, adjust the revision strings in the CLI and run the integration
suite on both backends.
