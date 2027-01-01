import CompositorServices
import SwiftUI

@main
struct WiVRnPyroWaveAVPApp: App {
    @StateObject private var client = StreamClient()
    @State private var isImmersiveOpen = false
    @AppStorage("eyeRes") private var eyeResText: String = "2160"

    var body: some Scene {
        WindowGroup {
            ContentView(client: client, isImmersiveOpen: $isImmersiveOpen)
        }
        .windowStyle(.plain)
        .windowResizability(.contentSize)

        ImmersiveSpace(id: "VRStream") {
            CompositorLayer(configuration: StreamLayerConfiguration()) { layerRenderer in
                let dim = UInt32(eyeResText) ?? 2160
                if let renderer = VRStreamRenderer(
                    layerRenderer: layerRenderer,
                    client: client,
                    eyeWidth: dim,
                    eyeHeight: dim
                ) {
                    renderer.startRenderLoop()
                }
            }
        }
        .immersionStyle(selection: .constant(.full), in: .full)
    }
}
