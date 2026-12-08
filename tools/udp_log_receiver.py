#!/usr/bin/env python3
"""
UDP Syslog Receiver for EagleEye ESP32 Camera
Run this on your computer to receive logs from the camera over LAN.

Usage:
    python3 udp_log_receiver.py [--port 514] [--bind 0.0.0.0]
"""

import socket
import argparse
import sys
from datetime import datetime

def main():
    parser = argparse.ArgumentParser(description='UDP Syslog Receiver for EagleEye')
    parser.add_argument('--port', type=int, default=514, help='UDP port to listen on (default: 514)')
    parser.add_argument('--bind', default='0.0.0.0', help='IP to bind to (default: 0.0.0.0)')
    args = parser.parse_args()

    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.bind((args.bind, args.port))
    print(f"Listening for EagleEye logs on {args.bind}:{args.port}...")
    print("Press Ctrl+C to stop\n")

    try:
        while True:
            data, addr = sock.recvfrom(4096)
            timestamp = datetime.now().strftime('%H:%M:%S.%f')[:-3]
            message = data.decode('utf-8', errors='replace').rstrip()
            print(f"[{timestamp}] {addr[0]}: {message}")
    except KeyboardInterrupt:
        print("\nStopping...")
    finally:
        sock.close()

if __name__ == '__main__':
    main()