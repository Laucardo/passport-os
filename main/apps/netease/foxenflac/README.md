# libfoxenflac

Passport OS uses the C decoder from [astoeckel/libfoxenflac, commit e491d2ec76709975f09d1820367a92a1772ccfb1](https://github.com/astoeckel/libfoxenflac/tree/e491d2ec76709975f09d1820367a92a1772ccfb1). The source and header retain their upstream copyright notices. The accompanying LICENSE contains the LGPL 2.1 terms.

On 2026-11-29, Passport OS added `passport_flac_init_split` so the ESP32-C3 can allocate the channel prediction buffers in separate heap blocks and keep the decoder state in its audio workspace. It also added `passport_flac_unread_bytes` so resuming an HTTP stream can account for the bit reader's prefetched bytes at a frame boundary.

The local decoder also emits zero directly for zero-bit escape-coded residuals, which avoids reading or sign-extending a zero-bit value.

For real-time ESP32-C3 playback the decoder reads whole Rice codes with 32-bit lookahead when they fit inside the current input chunk. It batches the same bytes through CRC-16 and retains the streaming path across chunk boundaries. Linear prediction uses 32-bit arithmetic when the channel bit width and coefficients bound the accumulator to that range.

If the final frame checksum spans two input chunks, the decoder waits for the complete footer before restoring the final channel's wasted bits and advancing the channel cursor.
