import ARKit
import CompositorServices
import Metal
import simd

struct StreamLayerConfiguration: CompositorLayerConfiguration {
    func makeConfiguration(
        capabilities: LayerRenderer.Capabilities,
        configuration: inout LayerRenderer.Configuration
    ) {
        let supportsFoveation = capabilities.supportsFoveation
        configuration.isFoveationEnabled = supportsFoveation
        configuration.colorFormat = .bgra8Unorm_srgb
        configuration.depthFormat = .depth32Float

        let options: LayerRenderer.Capabilities.SupportedLayoutsOptions =
            supportsFoveation ? [.foveationEnabled] : []
        let layouts = capabilities.supportedLayouts(options: options)
        configuration.layout = layouts.contains(.layered) ? .layered : .dedicated
    }
}

final class VRStreamRenderer {
    private let layerRenderer: LayerRenderer
    private let device: MTLDevice
    private let commandQueue: MTLCommandQueue
    private let pipelineState: MTLRenderPipelineState
    private let client: StreamClient
    private let eyeWidth: UInt32
    private let eyeHeight: UInt32

    private var decoders: [PyroWaveAVPDecoder?] = [nil, nil]
    private var lastFrameIds: [UInt64] = [0, 0]

    private let arSession = ARKitSession()
    private let worldTracking = WorldTrackingProvider()

    init?(layerRenderer: LayerRenderer, client: StreamClient, eyeWidth: UInt32, eyeHeight: UInt32) {
        self.layerRenderer = layerRenderer
        self.device = layerRenderer.device
        self.client = client
        self.eyeWidth = eyeWidth
        self.eyeHeight = eyeHeight

        guard let queue = device.makeCommandQueue(),
              let library = device.makeDefaultLibrary(),
              let vfn = library.makeFunction(name: "fullscreenVertex"),
              let ffn = library.makeFunction(name: "compositeEyeFragment")
        else {
            return nil
        }
        self.commandQueue = queue

        let pDesc = MTLRenderPipelineDescriptor()
        pDesc.vertexFunction = vfn
        pDesc.fragmentFunction = ffn
        pDesc.colorAttachments[0].pixelFormat = layerRenderer.configuration.colorFormat
        pDesc.depthAttachmentPixelFormat = layerRenderer.configuration.depthFormat
        pDesc.rasterSampleCount = 1

        guard let pso = try? device.makeRenderPipelineState(descriptor: pDesc) else {
            return nil
        }
        self.pipelineState = pso

        for eye in 0..<2 {
            var err: NSError?
            decoders[eye] = PyroWaveAVPDecoder(
                device: device,
                width: eyeWidth,
                height: eyeHeight,
                error: &err
            )
            if let err {
                print("[PyroWaveAVP] Eye \(eye) decoder init error: \(err.localizedDescription)")
            }
        }
    }

    func startRenderLoop() {
        Task {
            if WorldTrackingProvider.isSupported {
                do {
                    try await arSession.run([worldTracking])
                } catch {
                    print("[PyroWaveAVP] ARKit WorldTracking failed: \(error.localizedDescription)")
                }
            }
        }

        let renderThread = Thread {
            self.renderLoop()
        }
        renderThread.name = "PyroWaveRenderLoop"
        renderThread.qualityOfService = .userInteractive
        renderThread.start()
    }

    private func renderLoop() {
        defer {
            arSession.stop()
        }

        while true {
            switch layerRenderer.state {
            case .paused:
                layerRenderer.waitUntilRunning()
                continue
            case .running:
                autoreleasepool {
                    renderFrame()
                }
            case .invalidated:
                return
            @unknown default:
                return
            }
        }
    }

    private func renderFrame() {
        guard let frame = layerRenderer.queryNextFrame() else { return }

        frame.startUpdate()
        frame.endUpdate()

        guard let timing = frame.predictTiming() else { return }
        LayerRenderer.Clock().wait(until: timing.optimalInputTime)

        frame.startSubmission()
        defer { frame.endSubmission() }

        guard let drawable = frame.queryDrawable() else { return }

        // 1. Query 6DOF head pose from ARKit WorldTrackingProvider and send to PC
        let presentationTime = LayerRenderer.Clock.Instant.epoch.duration(to: drawable.frameTiming.presentationTime)
        let presentationSecs = TimeInterval(presentationTime.components.seconds) +
            TimeInterval(presentationTime.components.attoseconds) * 1e-18

        var deviceAnchor: DeviceAnchor?
        if worldTracking.state == .running {
            deviceAnchor = worldTracking.queryDeviceAnchor(atTimestamp: presentationSecs)
        }
        drawable.deviceAnchor = deviceAnchor

        if let anchor = deviceAnchor {
            let m = anchor.originFromAnchorTransform
            let q = simd_quatf(m)
            var pose = WireHeadsetPose()
            pose.posX = m.columns.3.x
            pose.posY = m.columns.3.y
            pose.posZ = m.columns.3.z
            pose.quatW = q.real
            pose.quatX = q.imag.x
            pose.quatY = q.imag.y
            pose.quatZ = q.imag.z
            // Fixed center fovea (0.5, 0.5)
            pose.gazeLeftU = 0.5
            pose.gazeLeftV = 0.5
            pose.gazeRightU = 0.5
            pose.gazeRightV = 0.5
            pose.timestampNs = UInt64(max(0.0, presentationSecs * 1e9))
            client.sendPose(pose)
        }

        guard let cmdBuf = commandQueue.makeCommandBuffer() else { return }

        // 2. Decode any newly received PYRW hybrid eye frames directly on the Metal GPU
        for eye in 0..<2 {
            if let dec = decoders[eye],
               let (frameData, fid) = client.takeLatestFrame(eyeIndex: eye, after: lastFrameIds[eye]) {
                if dec.decodeFrameData(frameData, commandBuffer: cmdBuf) {
                    lastFrameIds[eye] = fid
                }
            }
        }

        // 3. Composite peripheral wavelet + bit-exact RAW fovea into each Vision Pro eye slice
        for (viewIdx, view) in drawable.views.enumerated() {
            let eye = min(viewIdx, 1)
            let texIdx = view.textureMap.textureIndex
            let rpDesc = MTLRenderPassDescriptor()
            rpDesc.colorAttachments[0].texture = drawable.colorTextures[texIdx]
            rpDesc.colorAttachments[0].slice = view.textureMap.sliceIndex
            rpDesc.colorAttachments[0].loadAction = .clear
            rpDesc.colorAttachments[0].storeAction = .store
            rpDesc.colorAttachments[0].clearColor = MTLClearColor(red: 0.02, green: 0.03, blue: 0.05, alpha: 1.0)

            rpDesc.depthAttachment.texture = drawable.depthTextures[texIdx]
            rpDesc.depthAttachment.slice = view.textureMap.sliceIndex
            rpDesc.depthAttachment.loadAction = .clear
            rpDesc.depthAttachment.storeAction = .dontCare
            rpDesc.depthAttachment.clearDepth = 1.0

            if texIdx < drawable.rasterizationRateMaps.count {
                rpDesc.rasterizationRateMap = drawable.rasterizationRateMaps[texIdx]
            }

            guard let enc = cmdBuf.makeRenderCommandEncoder(descriptor: rpDesc) else { continue }
            enc.setViewport(view.textureMap.viewport)
            enc.setRenderPipelineState(pipelineState)

            if let dec = decoders[eye],
               let pY = dec.periphY,
               let pCb = dec.periphCb,
               let pCr = dec.periphCr,
               let fY = dec.foveaY,
               let fUV = dec.foveaUV {
                var uniforms = dec.lastFoveaRect
                enc.setFragmentBytes(&uniforms, length: MemoryLayout<PyroWaveFoveaRect>.size, index: 0)
                enc.setFragmentTexture(pY, index: 0)
                enc.setFragmentTexture(pCb, index: 1)
                enc.setFragmentTexture(pCr, index: 2)
                enc.setFragmentTexture(fY, index: 3)
                enc.setFragmentTexture(fUV, index: 4)
            } else {
                var empty = PyroWaveFoveaRect(
                    fx: 0, fy: 0, fw: 0, fh: 0, feather: 0,
                    eyeWidth: eyeWidth, eyeHeight: eyeHeight, hasFrame: 0
                )
                enc.setFragmentBytes(&empty, length: MemoryLayout<PyroWaveFoveaRect>.size, index: 0)
            }

            enc.drawPrimitives(type: .triangle, vertexStart: 0, vertexCount: 3)
            enc.endEncoding()
        }

        drawable.encodePresent(commandBuffer: cmdBuf)
        cmdBuf.commit()
    }
}
