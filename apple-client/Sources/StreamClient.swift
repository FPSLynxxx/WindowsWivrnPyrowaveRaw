import Foundation
import Darwin
import os

/// Matches `wivrn_win::HeadsetPose` in `windows-streamer/src/net_transport.h` (88 bytes).
struct WireHeadsetPose {
    var posX: Float = 0
    var posY: Float = 1.6
    var posZ: Float = 0
    var quatW: Float = 1
    var quatX: Float = 0
    var quatY: Float = 0
    var quatZ: Float = 0
    var gazeLeftU: Float = 0.5
    var gazeLeftV: Float = 0.5
    var gazeRightU: Float = 0.5
    var gazeRightV: Float = 0.5
    var timestampNs: UInt64 = 0
    var leftTanL: Float = 0
    var leftTanR: Float = 0
    var leftTanT: Float = 0
    var leftTanB: Float = 0
    var rightTanL: Float = 0
    var rightTanR: Float = 0
    var rightTanT: Float = 0
    var rightTanB: Float = 0
    var ipdMeters: Float = 0
}

private let kShardMagic: UInt32 = 0x5756524E // "WVRN"
private let kShardHeaderSize = 20

private final class EyeReassembler {
    var currentFrameIdx: UInt64 = 0
    var expectedShards: Int = 0
    var receivedCount: Int = 0
    var shards: [Data?] = []
    var shardNominalLen: Int = 1360

    private func assembleCurrent() -> Data {
        var totalBytes = 0
        for s in shards { totalBytes += s?.count ?? shardNominalLen }
        var full = Data(capacity: totalBytes)
        let zeroPad = Data(repeating: 0, count: shardNominalLen)
        for s in shards {
            if let d = s {
                full.append(d)
            } else {
                full.append(zeroPad)
            }
        }
        return full
    }

    func push(frameIdx: UInt64, shardIdx: Int, shardCount: Int, isEnd: Bool, payload: Data) -> Data? {
        guard shardCount > 0, shardCount <= 4096, shardIdx >= 0, shardIdx < shardCount else {
            return nil
        }
        var flushed: Data? = nil
        if frameIdx != currentFrameIdx {
            if frameIdx < currentFrameIdx && (currentFrameIdx - frameIdx) < 1000 {
                return nil // stale out-of-order shard
            }
            // If previous UDP frame had >=85% of shards, emit it partially so PyroWave degrades gracefully instead of dropping
            if expectedShards > 0 && receivedCount * 100 >= expectedShards * 85 {
                flushed = assembleCurrent()
            }
            currentFrameIdx = frameIdx
            expectedShards = shardCount
            receivedCount = 0
            shards = Array(repeating: nil, count: shardCount)
        }
        if shards.count != shardCount {
            expectedShards = shardCount
            receivedCount = 0
            shards = Array(repeating: nil, count: shardCount)
        }
        if shardIdx + 1 < shardCount && payload.count > 0 {
            shardNominalLen = payload.count
        }
        if shards[shardIdx] == nil {
            shards[shardIdx] = payload
            receivedCount += 1
        }
        if receivedCount == expectedShards || (isEnd && receivedCount * 100 >= expectedShards * 90) {
            let full = assembleCurrent()
            receivedCount = 0
            shards = Array(repeating: nil, count: expectedShards)
            return full
        }
        return flushed
    }
}

final class StreamClient: ObservableObject {
    @Published var isConnected: Bool = false
    @Published var statusText: String = "Disconnected"
    @Published var rxFps: Double = 0
    @Published var rxMbps: Double = 0
    @Published var framesReceived: UInt64 = 0

    private struct SharedState {
        var latestEyeFrame: [Data?] = [nil, nil]
        var latestEyeFrameId: [UInt64] = [0, 0]
        var tcpFd: Int32 = -1
        var udpFd: Int32 = -1
        var running: Bool = false
        var bytesSinceTick: UInt64 = 0
        var framesSinceTick: UInt64 = 0
        var totalFrames: UInt64 = 0
    }

    private let lock = OSAllocatedUnfairLock(initialState: SharedState())
    private var rxThread: Thread?
    private var statsTimer: DispatchSourceTimer?

    func start(host: String, port: UInt16, tcpOnly: Bool) {
        stop()
        AVPLogger.shared.configure(host: host, port: 9758)
        AVPLogger.shared.log("StreamClient.start host=\(host) port=\(port) tcpOnly=\(tcpOnly)")
        lock.withLock { $0.running = true }

        DispatchQueue.main.async {
            self.statusText = "Connecting to \(host):\(port)..."
            self.isConnected = false
        }

        let thread = Thread { [weak self] in
            self?.runLoop(host: host, port: port, tcpOnly: tcpOnly)
        }
        thread.name = "PyroWaveNetRx"
        thread.qualityOfService = .userInteractive
        rxThread = thread
        thread.start()

        let timer = DispatchSource.makeTimerSource(queue: .main)
        timer.schedule(deadline: .now() + 0.5, repeating: 0.5)
        timer.setEventHandler { [weak self] in
            guard let self else { return }
            let (bytes, frames, total) = self.lock.withLock { state -> (UInt64, UInt64, UInt64) in
                let b = state.bytesSinceTick
                let f = state.framesSinceTick
                state.bytesSinceTick = 0
                state.framesSinceTick = 0
                return (b, f, state.totalFrames)
            }
            // 0.5s window, 2 eyes per frame -> divide by 2 for stereo FPS
            self.rxFps = Double(frames)
            self.rxMbps = (Double(bytes) * 8.0 * 2.0) / 1_000_000.0
            self.framesReceived = total
        }
        timer.resume()
        statsTimer = timer
    }

    func stop() {
        statsTimer?.cancel()
        statsTimer = nil

        let (tfd, ufd) = lock.withLock { state -> (Int32, Int32) in
            state.running = false
            let t = state.tcpFd
            let u = state.udpFd
            state.tcpFd = -1
            state.udpFd = -1
            state.latestEyeFrame = [nil, nil]
            return (t, u)
        }
        if tfd >= 0 { Darwin.close(tfd) }
        if ufd >= 0 { Darwin.close(ufd) }
        rxThread = nil

        DispatchQueue.main.async {
            self.isConnected = false
            self.statusText = "Disconnected"
            self.rxFps = 0
            self.rxMbps = 0
        }
    }

    /// Sends an 88-byte `HeadsetPose` packet (with native asymmetric FOV tangents & IPD) over TCP to `windows-streamer`.
    func sendPose(_ pose: WireHeadsetPose) {
        let fd = lock.withLock { $0.tcpFd }
        guard fd >= 0 else { return }

        var buf = Data(capacity: 88)
        func appendLE<T>(_ v: T) {
            var copy = v
            withUnsafeBytes(of: &copy) { buf.append(contentsOf: $0) }
        }
        appendLE(pose.posX)
        appendLE(pose.posY)
        appendLE(pose.posZ)
        appendLE(pose.quatW)
        appendLE(pose.quatX)
        appendLE(pose.quatY)
        appendLE(pose.quatZ)
        appendLE(pose.gazeLeftU)
        appendLE(pose.gazeLeftV)
        appendLE(pose.gazeRightU)
        appendLE(pose.gazeRightV)
        appendLE(pose.timestampNs)
        appendLE(pose.leftTanL)
        appendLE(pose.leftTanR)
        appendLE(pose.leftTanT)
        appendLE(pose.leftTanB)
        appendLE(pose.rightTanL)
        appendLE(pose.rightTanR)
        appendLE(pose.rightTanT)
        appendLE(pose.rightTanB)
        appendLE(pose.ipdMeters)

        buf.withUnsafeBytes { raw in
            guard let ptr = raw.baseAddress else { return }
            _ = Darwin.send(fd, ptr, buf.count, 0)
        }
    }

    /// Pops the newest decoded-ready PYRW frame for `eyeIndex` (0 = Left, 1 = Right) if newer than `lastConsumedId`.
    func takeLatestFrame(eyeIndex: Int, after lastConsumedId: UInt64) -> (Data, UInt64)? {
        guard eyeIndex == 0 || eyeIndex == 1 else { return nil }
        return lock.withLock { state in
            let fid = state.latestEyeFrameId[eyeIndex]
            guard fid > lastConsumedId, let data = state.latestEyeFrame[eyeIndex] else {
                return nil
            }
            return (data, fid)
        }
    }

    private func runLoop(host: String, port: UInt16, tcpOnly: Bool) {
        // 1. Open UDP listener on `port` (if not TCP-only)
        var udpFd: Int32 = -1
        if !tcpOnly {
            udpFd = Darwin.socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP)
            if udpFd >= 0 {
                var yes: Int32 = 1
                setsockopt(udpFd, SOL_SOCKET, SO_REUSEADDR, &yes, socklen_t(MemoryLayout<Int32>.size))
                var rcvBuf: Int32 = 8 * 1024 * 1024
                setsockopt(udpFd, SOL_SOCKET, SO_RCVBUF, &rcvBuf, socklen_t(MemoryLayout<Int32>.size))

                var addr = sockaddr_in()
                addr.sin_len = UInt8(MemoryLayout<sockaddr_in>.size)
                addr.sin_family = sa_family_t(AF_INET)
                addr.sin_port = port.bigEndian
                addr.sin_addr = in_addr(s_addr: INADDR_ANY)

                let bound = withUnsafePointer(to: &addr) {
                    $0.withMemoryRebound(to: sockaddr.self, capacity: 1) {
                        Darwin.bind(udpFd, $0, socklen_t(MemoryLayout<sockaddr_in>.size))
                    }
                }
                if bound != 0 {
                    Darwin.close(udpFd)
                    udpFd = -1
                }
            }
            let finalUdpFd = udpFd
            lock.withLock { $0.udpFd = finalUdpFd }
        }

        // 2. Connect TCP control socket to PC
        let tcpFd = Darwin.socket(AF_INET, SOCK_STREAM, IPPROTO_TCP)
        guard tcpFd >= 0 else {
            DispatchQueue.main.async { self.statusText = "Failed to create TCP socket" }
            return
        }

        var noDelay: Int32 = 1
        setsockopt(tcpFd, IPPROTO_TCP, TCP_NODELAY, &noDelay, socklen_t(MemoryLayout<Int32>.size))

        var serverAddr = sockaddr_in()
        serverAddr.sin_len = UInt8(MemoryLayout<sockaddr_in>.size)
        serverAddr.sin_family = sa_family_t(AF_INET)
        serverAddr.sin_port = port.bigEndian
        guard inet_pton(AF_INET, host, &serverAddr.sin_addr) == 1 else {
            Darwin.close(tcpFd)
            DispatchQueue.main.async { self.statusText = "Invalid IPv4 address: \(host)" }
            return
        }

        let rc = withUnsafePointer(to: &serverAddr) {
            $0.withMemoryRebound(to: sockaddr.self, capacity: 1) {
                Darwin.connect(tcpFd, $0, socklen_t(MemoryLayout<sockaddr_in>.size))
            }
        }
        guard rc == 0 else {
            Darwin.close(tcpFd)
            DispatchQueue.main.async { self.statusText = "Connect failed (\(errno)) to \(host):\(port)" }
            return
        }

        lock.withLock { $0.tcpFd = tcpFd }
        AVPLogger.shared.log("TCP connected to \(host):\(port)")
        DispatchQueue.main.async {
            self.isConnected = true
            self.statusText = "Connected to \(host):\(port) (\(tcpOnly ? "TCP" : "UDP"))"
        }

        let reassemblers = [EyeReassembler(), EyeReassembler()]
        var pktBuf = [UInt8](repeating: 0, count: 4096)

        var loggedFirstShard = false
        func handleShard(_ data: UnsafeBufferPointer<UInt8>) {
            guard data.count >= kShardHeaderSize else { return }
            let base = data.baseAddress!
            let magic = base.withMemoryRebound(to: UInt32.self, capacity: 1) { $0.pointee }
            guard magic == kShardMagic else {
                if !loggedFirstShard {
                    loggedFirstShard = true
                    AVPLogger.shared.log("BAD shard magic=0x\(String(magic, radix: 16)) len=\(data.count)")
                }
                return
            }

            let streamIdx = Int(base[4])
            guard streamIdx == 0 || streamIdx == 1 else { return }
            let isEnd = (base[5] & 1) != 0

            let shardIdx = Int(UInt16(base[6]) | (UInt16(base[7]) << 8))
            let shardCount = Int(UInt16(base[8]) | (UInt16(base[9]) << 8))
            let payloadLen = Int(UInt16(base[10]) | (UInt16(base[11]) << 8))
            guard kShardHeaderSize + payloadLen <= data.count else { return }

            var frameIdx: UInt64 = 0
            memcpy(&frameIdx, base.advanced(by: 12), 8)

            if !loggedFirstShard {
                loggedFirstShard = true
                AVPLogger.shared.log("First shard OK eye=\(streamIdx) shard=\(shardIdx)/\(shardCount) len=\(payloadLen) fid=\(frameIdx)")
            }

            let payload = Data(bytes: base.advanced(by: kShardHeaderSize), count: payloadLen)
            if let full = reassemblers[streamIdx].push(
                frameIdx: frameIdx,
                shardIdx: shardIdx,
                shardCount: shardCount,
                isEnd: isEnd,
                payload: payload
            ) {
                let totalNow = lock.withLock { state -> UInt64 in
                    state.latestEyeFrame[streamIdx] = full
                    state.latestEyeFrameId[streamIdx] += 1
                    state.bytesSinceTick += UInt64(full.count)
                    state.framesSinceTick += 1
                    state.totalFrames += 1
                    return state.totalFrames
                }
                if totalNow <= 4 || totalNow % 180 == 0 {
                    AVPLogger.shared.log("Reassembled eye=\(streamIdx) fid=\(frameIdx) bytes=\(full.count) total=\(totalNow)")
                }
            }
        }

        if tcpOnly || udpFd < 0 {
            var hdrBuf = [UInt8](repeating: 0, count: kShardHeaderSize)
            while lock.withLock({ $0.running }) {
                if !recvExact(fd: tcpFd, dst: &hdrBuf, count: kShardHeaderSize) { break }
                let payloadLen = Int(UInt16(hdrBuf[10]) | (UInt16(hdrBuf[11]) << 8))
                if payloadLen > pktBuf.count - kShardHeaderSize { break }
                memcpy(&pktBuf, &hdrBuf, kShardHeaderSize)
                if payloadLen > 0 {
                    let ok = pktBuf.withUnsafeMutableBufferPointer { buf -> Bool in
                        var got = 0
                        while got < payloadLen {
                            let n = Darwin.recv(tcpFd, buf.baseAddress!.advanced(by: kShardHeaderSize + got), payloadLen - got, 0)
                            if n <= 0 { return false }
                            got += n
                        }
                        return true
                    }
                    if !ok { break }
                }
                pktBuf.withUnsafeBufferPointer { buf in
                    handleShard(UnsafeBufferPointer(start: buf.baseAddress, count: kShardHeaderSize + payloadLen))
                }
            }
        } else {
            while lock.withLock({ $0.running }) {
                let n = Darwin.recv(udpFd, &pktBuf, pktBuf.count, 0)
                if n <= 0 { break }
                pktBuf.withUnsafeBufferPointer { buf in
                    handleShard(UnsafeBufferPointer(start: buf.baseAddress, count: n))
                }
            }
        }

        DispatchQueue.main.async {
            self.isConnected = false
            self.statusText = "Disconnected"
        }
    }

    private func recvExact(fd: Int32, dst: inout [UInt8], count: Int) -> Bool {
        var got = 0
        return dst.withUnsafeMutableBufferPointer { buf in
            while got < count {
                let n = Darwin.recv(fd, buf.baseAddress!.advanced(by: got), count - got, 0)
                if n <= 0 { return false }
                got += n
            }
            return true
        }
    }
}
