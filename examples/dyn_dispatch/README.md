# Borrowed dispatch from an installed SDK

Copy this directory into a writable workspace. Put the SDK's bin directory
on PATH and set TOKA_LIB to its library directory. Run the following in the copy.

```sh
tokac -O0 main.tk -o source
./source
tokac -O2 -c --emit-interface provider.tk -o provider.o
mv provider.tk provider.saved
tokac --check-only --semantic-evidence=v2 main.tk
tokac -O2 main.tk provider.o -o replay
./replay
mv provider.saved provider.tk
```

Both programs exit 0. The shared call reads 32 and uses the default offset
of 7. The writable call adds 3 to the original meter. Forwarding a shared
view into `inspect` leaves the writable view available for `advance`.
Inspect the erasure record for the three declared slots. The call records
describe the declared methods independently of the runtime implementation.
