import Darwin
import Foundation
import os

final class AVPLogger: ObservableObject {
    static let shared = AVPLogger()

    @Published var lines: [String] = []

    private struct State {
        var fd: Int32 = -1
        var dst = sockaddr_in()
        var configured = false
    }

    private let lock = OSAllocatedUnfairLock(initialState: State())

    func configure(host: String, port: UInt16 = 9758) {
        lock.withLock { s in
            if s.fd < 0 {
                s.fd = Darwin.socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP)
            }
            var addr = sockaddr_in()
            addr.sin_len = UInt8(MemoryLayout<sockaddr_in>.size)
            addr.sin_family = sa_family_t(AF_INET)
            addr.sin_port = port.bigEndian
            if inet_pton(AF_INET, host, &addr.sin_addr) == 1 {
                s.dst = addr
                s.configured = true
            }
        }
    }

    func log(_ msg: String) {
        let ts = String(format: "%.2f", ProcessInfo.processInfo.systemUptime)
        let line = "[\(ts)] \(msg)"
        print(line)

        lock.withLock { s in
            guard s.configured, s.fd >= 0 else { return }
            let data = Data((line + "\n").utf8)
            var dst = s.dst
            data.withUnsafeBytes { raw in
                guard let ptr = raw.baseAddress else { return }
                withUnsafePointer(to: &dst) {
                    $0.withMemoryRebound(to: sockaddr.self, capacity: 1) { sa in
                        _ = Darwin.sendto(s.fd, ptr, data.count, 0, sa, socklen_t(MemoryLayout<sockaddr_in>.size))
                    }
                }
            }
        }

        DispatchQueue.main.async {
            self.lines.append(line)
            if self.lines.count > 12 {
                self.lines.removeFirst(self.lines.count - 12)
            }
        }
    }
}
