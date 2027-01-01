import ARKit
import CompositorServices
import Metal
import SwiftUI
import simd

struct StreamLayerConfiguration: CompositorLayerConfiguration {
    func makeConfiguration(
        capabilities: LayerRenderer.Capabilities,
        configuration: inout LayerRenderer.Configuration
    ) {
        // Enable hardware foveation (VRR) so CompositorServices unlocks full native micro-OLED resolution (~3660x3200)
        let useFoveation = capabilities.supportsFoveation
        configuration.isFoveationEnabled = useFoveation
        configuration.colorFormat = .bgra8Unorm_srgb
        configuration.depthFormat = .depth32Float

        let layouts = capabilities.supportedLayouts(options: useFoveation ? [.foveationEnabled] : [])
        if layouts.contains(.dedicated) {
            configuration.layout = .dedicated
        } else if layouts.contains(.layered) {
            configuration.layout = .layered
        } else {
            configuration.layout = .shared
        }
    }
}

final class VRStreamRenderer {
    private let layerRenderer: LayerRenderer
    private let device: MTLDevice
    private let commandQueue: MTLCommandQueue
    private let pipelineState: MTLRenderPipelineState
    private let depthState: MTLDepthStencilState
    private let client: StreamClient
    private let eyeWidth: UInt32
    private let eyeHeight: UInt32

    private var decoders: [PyroWaveAVPDecoder?] = [nil, nil]
    private var lastFrameIds: [UInt64] = [0, 0]
    private var renderTick: UInt64 = 0
    private var decodeOkCount: UInt64 = 0
    private var decodeFailCount: UInt64 = 0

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
              let vfn = library.makeFunction(name: "eyeQuadVertex"),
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

        let dsDesc = MTLDepthStencilDescriptor()
        dsDesc.depthCompareFunction = .always
        dsDesc.isDepthWriteEnabled = true
        guard let ds = device.makeDepthStencilState(descriptor: dsDesc) else {
            return nil
        }
        self.depthState = ds

        for eye in 0..<2 {
            do {
                decoders[eye] = try PyroWaveAVPDecoder(
                    device: device,
                    width: eyeWidth,
                    height: eyeHeight
                )
                AVPLogger.shared.log("PyroWaveAVPDecoder eye \(eye) init OK (\(eyeWidth)x\(eyeHeight))")
            } catch {
                AVPLogger.shared.log("PyroWaveAVPDecoder eye \(eye) init ERROR: \(error.localizedDescription)")
            }
        }
        AVPLogger.shared.log("VRStreamRenderer init OK layout=\(layerRenderer.configuration.layout) fmt=\(layerRenderer.configuration.colorFormat.rawValue)")
    }

    func startRenderLoop() {
        Task {
            if WorldTrackingProvider.isSupported {
                do {
                    try await arSession.run([worldTracking])
                    AVPLogger.shared.log("ARKit WorldTracking started state=\(worldTracking.state)")
                } catch {
                    AVPLogger.shared.log("ARKit WorldTracking ERROR: \(error.localizedDescription)")
                }
            } else {
                AVPLogger.shared.log("ARKit WorldTracking NOT supported")
            }
            let renderThread = Thread {
                self.renderLoop()
            }
            renderThread.name = "PyroWaveRenderLoop"
            renderThread.qualityOfService = .userInteractive
            renderThread.start()
        }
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

        guard let cmdBuf = commandQueue.makeCommandBuffer() else { return }

        frame.startSubmission()

        guard let drawable = frame.queryDrawable() else {
            return
        }

        // 1. Query 6DOF head pose from ARKit WorldTrackingProvider and send to PC
        let presentationTime = LayerRenderer.Clock.Instant.epoch.duration(to: drawable.frameTiming.presentationTime)
        let presentationSecs = TimeInterval(presentationTime.components.seconds) +
            TimeInterval(presentationTime.components.attoseconds) * 1e-18
        var currentHeadQuat = simd_quatf(ix: 0, iy: 0, iz: 0, r: 1)

        if worldTracking.state == .running,
           let anchor = worldTracking.queryDeviceAnchor(atTimestamp: presentationSecs) {
            drawable.deviceAnchor = anchor

            let m = anchor.originFromAnchorTransform
            let q = simd_quatf(m)
            currentHeadQuat = q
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

            // Report exact Vision Pro calibrated per-eye tangents (via computeProjection on visionOS 2.0+) + IPD
            if drawable.views.count >= 2 {
                func extractTangents(_ viewIdx: Int) -> SIMD4<Float> {
                    if #available(visionOS 2.0, *) {
                        let p = drawable.computeProjection(viewIndex: viewIdx)
                        if abs(p.columns.0.x) > 1e-4 && abs(p.columns.1.y) > 1e-4 {
                            let tanR = (1.0 + p.columns.2.x) / p.columns.0.x
                            let tanL = (1.0 - p.columns.2.x) / p.columns.0.x
                            let tanT = (1.0 + p.columns.2.y) / p.columns.1.y
                            let tanB = (1.0 - p.columns.2.y) / p.columns.1.y
                            return SIMD4<Float>(abs(tanL), abs(tanR), abs(tanT), abs(tanB))
                        }
                    }
                    return drawable.views[viewIdx].tangents
                }
                let lt = extractTangents(0)
                let rt = extractTangents(1)
                pose.leftTanL = lt.x
                pose.leftTanR = lt.y
                pose.leftTanT = lt.z
                pose.leftTanB = lt.w
                pose.rightTanL = rt.x
                pose.rightTanR = rt.y
                pose.rightTanT = rt.z
                pose.rightTanB = rt.w
                pose.ipdMeters = abs(drawable.views[1].transform.columns.3.x - drawable.views[0].transform.columns.3.x)

                // Place RAW 4:4:4 fovea at each eye's optical axis with ~2.0 m stereo convergence
                // (fuses cleanly on SteamVR Dashboard & cockpit instruments without per-eye box offset)
                let lDenX = max(lt.x + lt.y, 1e-3)
                let lDenY = max(lt.z + lt.w, 1e-3)
                let rDenX = max(rt.x + rt.y, 1e-3)
                let rDenY = max(rt.z + rt.w, 1e-3)
                let halfIpd = pose.ipdMeters * 0.5
                let convTan = halfIpd / 2.0 // 2.0 m nominal focal distance
                pose.gazeLeftU = (lt.x + convTan) / lDenX
                pose.gazeLeftV = lt.z / lDenY
                pose.gazeRightU = (rt.x - convTan) / rDenX
                pose.gazeRightV = rt.z / rDenY
            }
            client.sendPose(pose)
        }

        // 2. Decode any newly received PYRW hybrid eye frames on a dedicated Metal command buffer
        for eye in 0..<2 {
            if let dec = decoders[eye],
               let (frameData, fid) = client.takeLatestFrame(eyeIndex: eye, after: lastFrameIds[eye]) {
                if let decBuf = commandQueue.makeCommandBuffer() {
                    let ok = dec.decodeFrameData(frameData, commandBuffer: decBuf)
                    decBuf.addCompletedHandler { cb in
                        if let err = cb.error {
                            AVPLogger.shared.log("Decode cmdBuf GPU ERROR eye=\(eye): \(err.localizedDescription)")
                        }
                    }
                    decBuf.commit()
                    if ok {
                        lastFrameIds[eye] = fid
                        decodeOkCount += 1
                    } else {
                        decodeFailCount += 1
                    }
                }
            }
        }

        renderTick += 1
        if renderTick == 1 || renderTick == 30 || renderTick % 180 == 0 {
            let hasAnchor = (drawable.deviceAnchor != nil)
            let v0 = drawable.views.first?.textureMap.viewport
            let vpStr = v0.map { "\(Int($0.width))x\(Int($0.height))" } ?? "none"
            let d0 = decoders[0]
            let r0 = d0?.lastFoveaRect
            let resStr = d0.map { "\($0.width)x\($0.height)" } ?? "0x0"
            let fStr = r0.map { "has=\($0.hasFrame) res=\(resStr) fY=\(d0?.lastFoveaAvgY ?? 0) pY=\(d0?.lastPeriphAvgY ?? 0) pkt=\(d0?.lastPushOk ?? 0)/\(d0?.lastPushErr ?? 0) rdy=\(d0?.lastIsReady ?? false)" } ?? "nil"
            AVPLogger.shared.log("tick=\(renderTick) views=\(drawable.views.count) vp=\(vpStr) anc=\(hasAnchor) decOk=\(decodeOkCount) \(fStr)")
        }

        // 3. Composite peripheral wavelet + bit-exact RAW fovea into each Vision Pro eye slice
        for (viewIdx, view) in drawable.views.enumerated() {
            let eye = min(viewIdx, 1)
            let texIdx = view.textureMap.textureIndex
            let colorTex = drawable.colorTextures[texIdx]
            let depthTex = drawable.depthTextures[texIdx]
            if renderTick == 1 {
                let t = view.tangents
                let ex = view.transform.columns.3.x
                let r0 = view.transform.columns.0
                if #available(visionOS 2.0, *) {
                    let p = drawable.computeProjection(viewIndex: viewIdx)
                    let tanR = (1.0 + p.columns.2.x) / max(p.columns.0.x, 1e-4)
                    let tanL = (1.0 - p.columns.2.x) / max(p.columns.0.x, 1e-4)
                    let tanT = (1.0 + p.columns.2.y) / max(p.columns.1.y, 1e-4)
                    let tanB = (1.0 - p.columns.2.y) / max(p.columns.1.y, 1e-4)
                    AVPLogger.shared.log("view[\(viewIdx)] projTan=(\(String(format: "%.3f,%.3f,%.3f,%.3f", tanL, tanR, tanT, tanB))) eyeX=\(String(format: "%.4f", ex)) r0=(\(String(format: "%.3f,%.3f,%.3f", r0.x, r0.y, r0.z)))")
                } else {
                    AVPLogger.shared.log("view[\(viewIdx)] tangents=(\(String(format: "%.3f,%.3f,%.3f,%.3f", t.x, t.y, t.z, t.w))) eyeX=\(String(format: "%.4f", ex))")
                }
            }
            let rpDesc = MTLRenderPassDescriptor()
            rpDesc.colorAttachments[0].texture = colorTex
            rpDesc.colorAttachments[0].slice = view.textureMap.sliceIndex
            rpDesc.colorAttachments[0].loadAction = .clear
            rpDesc.colorAttachments[0].storeAction = .store
            rpDesc.colorAttachments[0].clearColor = MTLClearColor(red: 0.0, green: 0.0, blue: 0.0, alpha: 1.0)

            rpDesc.depthAttachment.texture = depthTex
            rpDesc.depthAttachment.slice = view.textureMap.sliceIndex
            rpDesc.depthAttachment.loadAction = .clear
            rpDesc.depthAttachment.storeAction = .store
            rpDesc.depthAttachment.clearDepth = 0.0

            if !drawable.rasterizationRateMaps.isEmpty {
                let rrmIdx = min(texIdx, drawable.rasterizationRateMaps.count - 1)
                rpDesc.rasterizationRateMap = drawable.rasterizationRateMaps[rrmIdx]
            }

            guard let enc = cmdBuf.makeRenderCommandEncoder(descriptor: rpDesc) else {
                AVPLogger.shared.log("ERROR: makeRenderCommandEncoder returned nil for view \(viewIdx)!")
                continue
            }
            enc.setViewport(view.textureMap.viewport)
            enc.setRenderPipelineState(pipelineState)
            enc.setDepthStencilState(depthState)

            let projMatrix: simd_float4x4
            let vt: SIMD4<Float>
            if #available(visionOS 2.0, *) {
                projMatrix = drawable.computeProjection(viewIndex: viewIdx)
                if abs(projMatrix.columns.0.x) > 1e-4 && abs(projMatrix.columns.1.y) > 1e-4 {
                    let tanR = (1.0 + projMatrix.columns.2.x) / projMatrix.columns.0.x
                    let tanL = (1.0 - projMatrix.columns.2.x) / projMatrix.columns.0.x
                    let tanT = (1.0 + projMatrix.columns.2.y) / projMatrix.columns.1.y
                    let tanB = (1.0 - projMatrix.columns.2.y) / projMatrix.columns.1.y
                    vt = SIMD4<Float>(abs(tanL), abs(tanR), abs(tanT), abs(tanB))
                } else {
                    vt = view.tangents
                }
            } else {
                vt = view.tangents
                projMatrix = matrix_identity_float4x4
            }

            // Build exact 3D quad MVP = computeProjection * R_view^-1 * R_cur^-1 * R_frame
            // Handles Vision Pro eye canting + hardware perspective-correct ATW + exact reverse-Z depth
            var viewRot = simd_float3x3(
                SIMD3<Float>(view.transform.columns.0.x, view.transform.columns.0.y, view.transform.columns.0.z),
                SIMD3<Float>(view.transform.columns.1.x, view.transform.columns.1.y, view.transform.columns.1.z),
                SIMD3<Float>(view.transform.columns.2.x, view.transform.columns.2.y, view.transform.columns.2.z)
            )
            var frameRot = simd_float3x3(currentHeadQuat)
            if let dec = decoders[eye], (dec.lastFoveaRect.frameFlags & 8) != 0 {
                let fq = simd_quatf(
                    ix: dec.lastFoveaRect.frameQuatX,
                    iy: dec.lastFoveaRect.frameQuatY,
                    iz: dec.lastFoveaRect.frameQuatZ,
                    r: dec.lastFoveaRect.frameQuatW
                )
                if simd_length(fq.vector) > 0.5 {
                    frameRot = simd_float3x3(simd_normalize(fq))
                }
            }
            let curRot = simd_float3x3(currentHeadQuat)
            let mvRot = viewRot.transpose * curRot.transpose * frameRot
            let mv4 = simd_float4x4(
                SIMD4<Float>(mvRot.columns.0, 0),
                SIMD4<Float>(mvRot.columns.1, 0),
                SIMD4<Float>(mvRot.columns.2, 0),
                SIMD4<Float>(0, 0, 0, 1)
            )
            var vtxUniforms = PyroWaveQuadVertexUniforms(mvp: projMatrix * mv4, tangents: vt)
            enc.setVertexBytes(&vtxUniforms, length: MemoryLayout<PyroWaveQuadVertexUniforms>.size, index: 0)

            if let dec = decoders[eye],
               let pY = dec.periphY,
               let pCb = dec.periphCb,
               let pCr = dec.periphCr,
               let fY = dec.foveaY,
               let fUV = dec.foveaUV,
               let fRGBA = dec.foveaRGBA {
                var uniforms = dec.lastFoveaRect
                uniforms.tanLeft = vt.x
                uniforms.tanRight = vt.y
                uniforms.tanTop = vt.z
                uniforms.tanBottom = vt.w
                uniforms.srcTan = 1.428148
                uniforms.curQuatW = currentHeadQuat.real
                uniforms.curQuatX = currentHeadQuat.imag.x
                uniforms.curQuatY = currentHeadQuat.imag.y
                uniforms.curQuatZ = currentHeadQuat.imag.z
                enc.setFragmentBytes(&uniforms, length: MemoryLayout<PyroWaveFoveaRect>.size, index: 0)
                enc.setFragmentTexture(pY, index: 0)
                enc.setFragmentTexture(pCb, index: 1)
                enc.setFragmentTexture(pCr, index: 2)
                enc.setFragmentTexture(fY, index: 3)
                enc.setFragmentTexture(fUV, index: 4)
                enc.setFragmentTexture(fRGBA, index: 5)
            } else {
                var empty = PyroWaveFoveaRect(
                    fx: 0, fy: 0, fw: 0, fh: 0, feather: 0,
                    eyeWidth: eyeWidth, eyeHeight: eyeHeight, hasFrame: 0,
                    tanLeft: vt.x, tanRight: vt.y, tanTop: vt.z, tanBottom: vt.w,
                    srcTan: 1.428148, frameFlags: 0,
                    frameQuatW: 1, frameQuatX: 0, frameQuatY: 0, frameQuatZ: 0,
                    curQuatW: 1, curQuatX: 0, curQuatY: 0, curQuatZ: 0,
                    pad1: 0, pad2: 0
                )
                enc.setFragmentBytes(&empty, length: MemoryLayout<PyroWaveFoveaRect>.size, index: 0)
            }

            enc.drawPrimitives(type: .triangleStrip, vertexStart: 0, vertexCount: 4)
            enc.endEncoding()
        }

        cmdBuf.addCompletedHandler { cb in
            if let err = cb.error {
                AVPLogger.shared.log("Present cmdBuf GPU ERROR: \(err.localizedDescription)")
            }
        }
        drawable.encodePresent(commandBuffer: cmdBuf)
        cmdBuf.commit()
        frame.endSubmission()
    }
}
