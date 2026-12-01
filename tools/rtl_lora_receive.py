import argparse
import json
import os
import signal
import struct
import subprocess
import sys


def parse_args():
    parser = argparse.ArgumentParser(description="Receive LoRa packets from an RTL-SDR")
    parser.add_argument("--capture-bin", required=True, help="Path to the rtl_iq_stream executable")
    parser.add_argument("--center-hz", type=int, required=True)
    parser.add_argument("--capture-rate", type=int, required=True, help="Complex samples per second")
    parser.add_argument("--device", type=int, default=0)
    parser.add_argument("--ppm", type=int, default=0)
    parser.add_argument("--gain", type=int, help="Manual tuner gain in tenths of a dB; default: auto")
    parser.add_argument("--cutoff-hz", type=int, default=0, help="Zero bypasses the custom C DSP")
    parser.add_argument("--shift-hz", type=int, default=0, help="Signed baseband offset to remove")
    parser.add_argument("--taps", type=int, default=65)
    parser.add_argument("--bandwidth", type=int, required=True, help="LoRa bandwidth in Hz")
    parser.add_argument("--sf", type=int, choices=range(5, 13), required=True)
    parser.add_argument("--oversampling", type=int, choices=range(2, 9), default=4)
    parser.add_argument("--preamble", type=int, default=8, help="Number of preamble upchirps")
    parser.add_argument("--ldro", choices=("off", "on", "auto"), default="auto")
    parser.add_argument("--invert-iq", action="store_true")
    sync = parser.add_mutually_exclusive_group(required=True)
    sync.add_argument("--sync-word", type=lambda text: int(text, 0), help="LoRa sync byte, e.g. 0x12")
    sync.add_argument("--discover-sync", action="store_true", help="Accept any sync word")
    parser.add_argument("--implicit", action="store_true", help="Use an implicit LoRa header")
    parser.add_argument("--cr", type=int, choices=range(1, 5), help="Implicit CR: 1=4/5 through 4=4/8")
    parser.add_argument("--payload-length", type=int, help="Implicit LoRa payload length")
    parser.add_argument("--phy-crc", choices=("on", "off"), help="Implicit LoRa PHY CRC setting")
    args = parser.parse_args()

    if not 0 < args.bandwidth < args.capture_rate or not 0 < args.center_hz <= 0xFFFFFFFF:
        parser.error("set a valid center frequency and a capture rate greater than the LoRa bandwidth")
    if not 6 <= args.preamble <= 65535:
        parser.error("--preamble must be between 6 and 65535")
    if args.sync_word is not None and not 0 <= args.sync_word <= 255:
        parser.error("--sync-word must be one byte")
    if args.cutoff_hz < 0 or (args.shift_hz != 0 and args.cutoff_hz == 0):
        parser.error("frequency shifting requires a positive --cutoff-hz to enable C DSP")
    if 2 * abs(args.shift_hz) + args.bandwidth >= args.capture_rate:
        parser.error("the shifted LoRa channel must fit inside the capture bandwidth")
    if args.implicit:
        if args.cr is None or args.payload_length is None or args.phy_crc is None:
            parser.error("--implicit requires --cr, --payload-length and --phy-crc")
        minimum_length = 2 if args.phy_crc == "on" else 1
        if not minimum_length <= args.payload_length <= 255:
            parser.error(f"implicit payload length must be between {minimum_length} and 255")
    elif any(value is not None for value in (args.cr, args.payload_length, args.phy_crc)):
        parser.error("--cr, --payload-length and --phy-crc apply only to --implicit")
    return args


def read_stream_header(fd):
    header = bytearray()
    while len(header) < 12:
        chunk = os.read(fd, 12 - len(header))
        if not chunk:
            raise RuntimeError("capture exited before sending its IQ stream header")
        header.extend(chunk)
    magic, sample_rate, center_hz = struct.unpack("<4sII", header)
    if magic != b"IQF1" or not sample_rate or not center_hz:
        raise RuntimeError("invalid IQ stream header")
    return sample_rate, center_hz


def make_packet_sink(gr, numpy, pmt, output_fd, capture):
    class PacketSink(gr.sync_block):
        def __init__(self):
            gr.sync_block.__init__(self, "LoRa packet output", [numpy.uint8], None)
            self.frame_info = pmt.intern("frame_info")
            self.payload_length = pmt.intern("pay_len")
            self.crc_present = pmt.intern("crc")
            self.crc_valid = pmt.intern("crc_valid")
            self.remaining = 0
            self.payload = bytearray()
            self.phy_crc_ok = None
            self.error = None

        def append_payload(self, data):
            count = min(len(data), self.remaining)
            if count == 0:
                return
            self.payload.extend(data[:count].tobytes())
            self.remaining -= count
            if self.remaining == 0:
                record = {
                    "length": len(self.payload),
                    "phy_crc_ok": self.phy_crc_ok,
                    "payload_hex": self.payload.hex(),
                }
                encoded = (json.dumps(record) + "\n").encode("ascii")
                offset = 0
                while offset < len(encoded):
                    written = os.write(output_fd, encoded[offset:])
                    if written == 0:
                        raise RuntimeError("packet output closed")
                    offset += written

        def work(self, input_items, output_items):
            data = input_items[0]
            start = self.nitems_read(0)
            tags = self.get_tags_in_window(0, 0, len(data), self.frame_info)
            cursor = 0
            try:
                for tag in sorted(tags, key=lambda tag: tag.offset):
                    offset = tag.offset - start
                    self.append_payload(data[cursor:offset])
                    if self.remaining:
                        raise RuntimeError("new LoRa frame started before the previous payload ended")
                    self.remaining = pmt.to_long(
                        pmt.dict_ref(tag.value, self.payload_length, pmt.PMT_NIL))
                    if not 1 <= self.remaining <= 255:
                        raise RuntimeError("invalid LoRa packet length")
                    crc = pmt.to_long(pmt.dict_ref(tag.value, self.crc_present, pmt.PMT_NIL))
                    self.phy_crc_ok = (
                        pmt.to_bool(pmt.dict_ref(tag.value, self.crc_valid, pmt.PMT_NIL))
                        if crc else None)
                    self.payload.clear()
                    cursor = offset
                self.append_payload(data[cursor:])
            except (OSError, RuntimeError, ValueError, TypeError) as error:
                self.error = error
                capture.terminate()
                return -1
            return len(data)

    return PacketSink()


def stop_on_signal(_signal_number, _frame):
    raise KeyboardInterrupt


def run_receiver(args, output_fd):
    from gnuradio import blocks, gr, lora_sdr
    from gnuradio.filter import pfb
    import numpy
    import pmt

    if sys.byteorder != "little" or gr.sizeof_gr_complex != 8:
        raise RuntimeError("the IQ stream requires little-endian complex float32")

    command = [
        args.capture_bin, str(args.center_hz), str(args.capture_rate), str(args.bandwidth),
        str(args.device), str(args.ppm), "auto" if args.gain is None else str(args.gain),
        str(args.cutoff_hz), str(args.shift_hz), str(args.taps),
    ]
    with subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                          start_new_session=True) as capture:
        started = False
        try:
            fd = capture.stdout.fileno()
            capture_rate, center_hz = read_stream_header(fd)
            target_rate = args.bandwidth * args.oversampling
            carrier_hz = center_hz + args.shift_hz
            if not 0 < carrier_hz <= 0xFFFFFFFF:
                raise RuntimeError("invalid LoRa carrier frequency after applying the shift")
            if 2 * abs(args.shift_hz) + args.bandwidth >= capture_rate:
                raise RuntimeError("the LoRa channel does not fit the actual RTL-SDR sample rate")
            print(f"RTL-SDR: {center_hz} Hz, {capture_rate} samples/s; decoder: "
                  f"{carrier_hz} Hz, {target_rate} samples/s", file=sys.stderr)

            graph = gr.top_block("RTL-SDR LoRa receive")
            graph.handle_sigint = False
            source = blocks.file_descriptor_source(gr.sizeof_gr_complex, os.dup(fd), False)
            last_block = source
            if args.invert_iq:
                conjugate = blocks.conjugate_cc()
                graph.connect(last_block, conjugate)
                last_block = conjugate
            if capture_rate != target_rate:
                resampler = pfb.arb_resampler_ccf(target_rate / capture_rate)
                graph.connect(last_block, resampler)
                last_block = resampler

            sync_word = [0, 0] if args.discover_sync else [args.sync_word]
            ldro = {"off": 0, "on": 1, "auto": 2}[args.ldro]
            sync = lora_sdr.frame_sync(carrier_hz, args.bandwidth, args.sf, args.implicit,
                                       sync_word, args.oversampling, args.preamble)
            soft = True
            header = lora_sdr.header_decoder(args.implicit, args.cr or 1,
                                             args.payload_length or 255,
                                             args.phy_crc == "on", ldro, False)
            packets = make_packet_sink(gr, numpy, pmt, output_fd, capture)
            graph.connect(last_block, sync, lora_sdr.fft_demod(soft, True),
                          lora_sdr.gray_mapping(soft), lora_sdr.deinterleaver(soft),
                          lora_sdr.hamming_dec(soft), header, lora_sdr.dewhitening(),
                          lora_sdr.crc_verif(0, False), packets)
            graph.msg_connect((header, "frame_info"), (sync, "frame_info"))
            graph.start()
            started = True
            capture.stdin.write(b"\x01")
            capture.stdin.close()
            graph.wait()
            started = False
            if packets.error is not None:
                raise RuntimeError(f"LoRa packet output failed: {packets.error}")
            status = capture.wait(timeout=3)
            if status:
                raise RuntimeError(f"RTL-SDR capture stopped with status {status}")
        finally:
            if capture.poll() is None:
                capture.terminate()
                try:
                    capture.wait(timeout=3)
                except subprocess.TimeoutExpired:
                    capture.kill()
                    capture.wait()
            if started:
                graph.stop()
                graph.wait()


def main():
    args = parse_args()
    signal.signal(signal.SIGTERM, stop_on_signal)
    output_fd = os.dup(sys.stdout.fileno())
    was_blocking = os.get_blocking(output_fd)
    try:
        os.dup2(sys.stderr.fileno(), sys.stdout.fileno())
        os.set_blocking(output_fd, False)
        run_receiver(args, output_fd)
    except KeyboardInterrupt:
        return 130
    except ImportError as error:
        print(f"Use Python from a GNU Radio 3.10 environment with gr-lora_sdr: {error}",
              file=sys.stderr)
        return 1
    except (OSError, RuntimeError, ValueError, subprocess.TimeoutExpired) as error:
        print(error, file=sys.stderr)
        return 1
    finally:
        os.set_blocking(output_fd, was_blocking)
        os.close(output_fd)
    return 0


if __name__ == "__main__":
    sys.exit(main())
