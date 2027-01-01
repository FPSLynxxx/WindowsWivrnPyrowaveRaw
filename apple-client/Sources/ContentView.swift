import SwiftUI

struct ContentView: View {
    @ObservedObject var client: StreamClient
    @ObservedObject private var logger = AVPLogger.shared
    @Binding var isImmersiveOpen: Bool

    @AppStorage("pcHost") private var pcHost: String = "192.168.1.100"
    @AppStorage("pcPort") private var pcPortText: String = "9757"
    @AppStorage("eyeRes") private var eyeResText: String = "2160"
    @AppStorage("tcpOnly") private var tcpOnly: Bool = false

    @Environment(\.openImmersiveSpace) private var openImmersiveSpace
    @Environment(\.dismissImmersiveSpace) private var dismissImmersiveSpace

    var body: some View {
        Group {
            if isImmersiveOpen {
                // Compact floating exit pill so the launcher window never blocks the center 384x384 RAW fovea
                HStack(spacing: 14) {
                    Circle()
                        .fill(client.isConnected ? Color.green : Color.orange)
                        .frame(width: 10, height: 10)
                    Text(String(format: "%.0f fps • %.0f Mbps", client.rxFps, client.rxMbps))
                        .font(.caption.monospacedDigit())
                    Button {
                        Task { await toggleStream() }
                    } label: {
                        Label("Exit VR", systemImage: "xmark.circle.fill")
                            .font(.subheadline.bold())
                            .frame(minHeight: 44)
                    }
                    .buttonStyle(.borderedProminent)
                    .buttonBorderShape(.capsule)
                    .hoverEffect(.highlight)
                    .tint(Color.red)
                }
                .padding(.horizontal, 18)
                .padding(.vertical, 10)
                .glassBackgroundEffect(in: Capsule())
            } else {
                VStack(spacing: 18) {
                    headerSection
                    configCard
                    actionSection
                    if !logger.lines.isEmpty {
                        ScrollView {
                            VStack(alignment: .leading, spacing: 2) {
                                ForEach(Array(logger.lines.enumerated()), id: \.offset) { _, line in
                                    Text(line)
                                        .font(.caption2.monospaced())
                                        .foregroundStyle(Color.secondary)
                                        .frame(maxWidth: .infinity, alignment: .leading)
                                }
                            }
                            .padding(10)
                        }
                        .frame(height: 120)
                        .background(Color.black.opacity(0.28), in: RoundedRectangle(cornerRadius: 14, style: .continuous))
                    }
                }
                .padding(32)
                .frame(width: 560)
                .glassBackgroundEffect(in: RoundedRectangle(cornerRadius: 28, style: .continuous))
            }
        }
    }

    private var headerSection: some View {
        HStack(spacing: 16) {
            Image(systemName: "bolt.horizontal.circle.fill")
                .font(.system(size: 40))
                .foregroundStyle(client.isConnected ? Color.green : Color.cyan)

            VStack(alignment: .leading, spacing: 4) {
                Text("PyroWave VR (Barebones)")
                    .font(.title2.bold())
                Text("6DOF ARKit • Fixed Center RAW Fovea • Native Metal")
                    .font(.subheadline)
                    .foregroundStyle(Color.secondary)
            }

            Spacer()

            statusPill
        }
    }

    private var statusPill: some View {
        HStack(spacing: 8) {
            Circle()
                .fill(client.isConnected ? Color.green : Color.orange)
                .frame(width: 10, height: 10)
            Text(client.isConnected
                 ? String(format: "%.0f fps • %.0f Mbps", client.rxFps, client.rxMbps)
                 : client.statusText)
                .font(.caption.monospacedDigit())
                .lineLimit(1)
        }
        .padding(.horizontal, 14)
        .padding(.vertical, 8)
        .background(Color.black.opacity(0.22), in: Capsule())
    }

    private var configCard: some View {
        VStack(spacing: 16) {
            HStack(spacing: 16) {
                Text("PC IPv4")
                    .frame(width: 130, alignment: .leading)
                    .foregroundStyle(Color.secondary)
                TextField("192.168.1.100", text: $pcHost)
                    .textFieldStyle(.roundedBorder)
                    .autocorrectionDisabled()
                    .disabled(isImmersiveOpen)
            }

            HStack(spacing: 16) {
                Text("Port")
                    .frame(width: 130, alignment: .leading)
                    .foregroundStyle(Color.secondary)
                TextField("9757", text: $pcPortText)
                    .textFieldStyle(.roundedBorder)
                    .disabled(isImmersiveOpen)
            }

            HStack(spacing: 16) {
                Text("Eye Resolution")
                    .frame(width: 130, alignment: .leading)
                    .foregroundStyle(Color.secondary)
                TextField("2160", text: $eyeResText)
                    .textFieldStyle(.roundedBorder)
                    .disabled(isImmersiveOpen)
            }

            Toggle("TCP-only transport (debug fallback)", isOn: $tcpOnly)
                .disabled(isImmersiveOpen)
                .padding(.top, 4)
        }
        .padding(20)
        .background(Color.black.opacity(0.18), in: RoundedRectangle(cornerRadius: 20, style: .continuous))
    }

    private var actionSection: some View {
        HStack(spacing: 20) {
            Button {
                Task { await toggleStream() }
            } label: {
                Label(
                    isImmersiveOpen ? "Exit VR Stream" : "Enter VR Stream",
                    systemImage: isImmersiveOpen ? "xmark.circle.fill" : "visionpro.fill"
                )
                .font(.headline)
                .frame(maxWidth: .infinity, minHeight: 48)
            }
            .buttonStyle(.borderedProminent)
            .buttonBorderShape(.capsule)
            .hoverEffect(.highlight)
            .tint(isImmersiveOpen ? Color.red : Color.blue)
        }
    }

    private func toggleStream() async {
        if isImmersiveOpen {
            await dismissImmersiveSpace()
            client.stop()
            isImmersiveOpen = false
            return
        }

        let port = UInt16(pcPortText) ?? 9757
        client.start(host: pcHost.trimmingCharacters(in: .whitespacesAndNewlines),
                     port: port,
                     tcpOnly: tcpOnly)

        let res = await openImmersiveSpace(id: "VRStream")
        switch res {
        case .opened:
            isImmersiveOpen = true
        case .userCancelled, .error:
            client.stop()
            isImmersiveOpen = false
        @unknown default:
            client.stop()
            isImmersiveOpen = false
        }
    }
}
