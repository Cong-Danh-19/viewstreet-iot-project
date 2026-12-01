const express = require('express');
const mediaRepo = require('../repositories/mediaRepo');
const registry = require('../services/nodeRegistry');
const stateManager = require('../services/stateManager');
const routingService = require('../services/routingService');

const mjpegClients = new Map();       // nodeId -> Set<Response>
const latestFrames = new Map();       // nodeId -> { id, buffer, mimeType, ts, sizeBytes }
const lastDbSaveAt = new Map();       // nodeId -> timestamp (ms)
const dbSaveInFlight = new Set();     // nodeId currently writing snapshot to PostgreSQL
const lastNetBroadcastAt = new Map(); // nodeId -> timestamp (ms)

const DB_SNAPSHOT_INTERVAL_MS = 2500; // Lưu snapshot xuống PostgreSQL tối đa mỗi 2.5s để không nghẽn luồng video
const NET_UPDATE_INTERVAL_MS = 2000;  // Giãn cách phát network_update khi stream camera tốc độ cao

function writeMjpegFrame(res, jpegBuffer) {
    if (res.writableEnded || res.destroyed) return;
    // Backpressure: bỏ qua khung hình cho client đang nghẽn băng thông (>256KB chưa xả) để tránh dồn trễ video
    if (res.writableLength > 256 * 1024) return;
    const header =
        `--frame\r\n` +
        `Content-Type: image/jpeg\r\n` +
        `Content-Length: ${jpegBuffer.length}\r\n\r\n`;
    res.write(header);
    res.write(jpegBuffer);
    res.write('\r\n');
}

function broadcastMjpegFrame(nodeId, jpegBuffer) {
    const clients = mjpegClients.get(nodeId);
    if (!clients || clients.size === 0) return;
    for (const res of clients) {
        writeMjpegFrame(res, jpegBuffer);
    }
}

module.exports = function createCameraRoutes(io) {
    const router = express.Router();

    const rawMediaParser = express.raw({
        type: ['image/jpeg', 'image/png', 'video/mp4', 'application/octet-stream'],
        limit: '15mb',
    });

    /**
     * POST /api/camera/upload?nodeId=node_1&type=image|video
     * Nhận ảnh JPEG/PNG hoặc video MP4 trực tiếp qua HTTP từ ESP32-CAM.
     * Phát luồng MJPEG + WebSocket tức thì từ RAM (<1ms), lưu PostgreSQL bất đồng bộ đối với luồng cao tốc.
     */
    router.post('/upload', rawMediaParser, async (req, res) => {
        try {
            const nodeId = String(
                req.headers['x-node-id'] ||
                req.query.nodeId ||
                (req.body && !Buffer.isBuffer(req.body) ? req.body.nodeId : '') ||
                ''
            ).trim();

            if (!nodeId || !registry.isValidId(nodeId)) {
                return res.status(400).json({ ok: false, error: 'Thiếu hoặc sai định dạng nodeId' });
            }

            if (!registry.isRegistered(nodeId)) {
                await registry.recordPending(nodeId, 'http_camera');
                if (io) io.emit('pending_nodes', registry.listPending());
                return res.status(202).json({
                    ok: false,
                    error: `Node '${nodeId}' chưa được duyệt, đã đưa vào hàng chờ trong PostgreSQL`,
                });
            }

            const contentType = req.headers['content-type'] || 'image/jpeg';
            const mediaType = req.query.type === 'video' || contentType.startsWith('video/')
                ? 'video'
                : 'image';

            let buffer = null;
            let resolvedMime = contentType.split(';')[0].trim();

            if (Buffer.isBuffer(req.body) && req.body.length > 0) {
                buffer = req.body;
            } else if (req.body && typeof req.body.image === 'string') {
                const match = req.body.image.match(/^data:([^;]+);base64,(.+)$/);
                if (match) {
                    resolvedMime = match[1];
                    buffer = Buffer.from(match[2], 'base64');
                } else {
                    resolvedMime = 'image/jpeg';
                    buffer = Buffer.from(req.body.image, 'base64');
                }
            }

            if (!buffer || buffer.length === 0) {
                return res.status(400).json({ ok: false, error: 'Dữ liệu hình ảnh/video trống' });
            }

            const now = Date.now();
            const isEspStream = Boolean(req.headers['x-node-id']) && mediaType === 'image';

            // 1. Cập nhật trạng thái online trong RAM (không chặn truy vấn DB trên mỗi khung hình)
            stateManager.touchOnline(nodeId);
            routingService.wakeRelays(stateManager);
            const fullState = stateManager.getState();
            const routeInfo = routingService.evaluateRoutes(fullState, { source: nodeId });
            const routingSummary = {
                optimalRoute: routeInfo.optimalRoute,
                optimalPath: routeInfo.optimalPath,
                totalCost: routeInfo.totalCost,
            };

            if (mediaType === 'image') {
                const prevCached = latestFrames.get(nodeId);
                const cachedEntry = {
                    id: prevCached ? prevCached.id : null,
                    nodeId,
                    mediaType,
                    mimeType: resolvedMime,
                    buffer,
                    sizeBytes: buffer.length,
                    ts: now,
                };
                latestFrames.set(nodeId, cachedEntry);

                // 2. Đẩy khung hình ngay lập tức sang luồng MJPEG & WebSocket nhị phân (không đợi PostgreSQL)
                broadcastMjpegFrame(nodeId, buffer);
                if (io) {
                    io.volatile.to(`cam:${nodeId}`).emit('camera_frame', {
                        id: cachedEntry.id,
                        nodeId,
                        mediaType,
                        mimeType: resolvedMime,
                        jpeg: buffer,
                        ts: now,
                        sizeBytes: buffer.length,
                        routing: routingSummary,
                    });
                }

                // Phát network_update có giãn cách để tránh quá tải giao diện khi camera gửi 10-15 FPS
                if (io && now - (lastNetBroadcastAt.get(nodeId) || 0) >= NET_UPDATE_INTERVAL_MS) {
                    lastNetBroadcastAt.set(nodeId, now);
                    io.emit('network_update', fullState);
                }

                // 3. Lưu PostgreSQL: đồng bộ nếu bấm nút Test trên Web, bất đồng bộ (mỗi 2.5s) nếu ESP32 stream liên tục
                if (!isEspStream) {
                    const saved = await mediaRepo.saveMedia(nodeId, buffer, { mediaType, mimeType: resolvedMime });
                    cachedEntry.id = saved.id;
                    lastDbSaveAt.set(nodeId, now);
                    return res.json({ ok: true, ...saved, routing: routingSummary });
                }

                if (!dbSaveInFlight.has(nodeId) && now - (lastDbSaveAt.get(nodeId) || 0) >= DB_SNAPSHOT_INTERVAL_MS) {
                    dbSaveInFlight.add(nodeId);
                    lastDbSaveAt.set(nodeId, now);
                    mediaRepo
                        .saveMedia(nodeId, buffer, { mediaType, mimeType: resolvedMime })
                        .then((saved) => {
                            const cur = latestFrames.get(nodeId);
                            if (cur) cur.id = saved.id;
                        })
                        .catch((err) => console.error('[HTTP Camera] Lỗi lưu nền PostgreSQL:', err.message))
                        .finally(() => dbSaveInFlight.delete(nodeId));
                }

                return res.status(200).json({ ok: true });
            }

            // Video MP4: lưu trực tiếp vào PostgreSQL
            const saved = await mediaRepo.saveMedia(nodeId, buffer, { mediaType, mimeType: resolvedMime });
            if (io) {
                io.emit('network_update', fullState);
                io.to(`cam:${nodeId}`).emit('camera_video_uploaded', saved);
            }
            return res.json({ ok: true, ...saved, routing: routingSummary });
        } catch (err) {
            console.error('[HTTP Camera] Lỗi upload:', err);
            return res.status(500).json({ ok: false, error: 'Lỗi lưu media vào PostgreSQL' });
        }
    });

    /**
     * GET /api/camera/:nodeId/stream
     * Luồng video HTTP MJPEG trực tiếp (tắt Nagle TCP_NODELAY & gửi ngay ảnh gần nhất khi vừa kết nối)
     */
    router.get('/:nodeId/stream', async (req, res) => {
        const { nodeId } = req.params;
        if (req.socket) req.socket.setNoDelay(true);

        res.writeHead(200, {
            'Content-Type': 'multipart/x-mixed-replace; boundary=frame',
            'Cache-Control': 'no-cache, no-store, must-revalidate',
            'Pragma': 'no-cache',
            'X-Accel-Buffering': 'no',
            'Connection': 'keep-alive',
        });

        if (!mjpegClients.has(nodeId)) mjpegClients.set(nodeId, new Set());
        mjpegClients.get(nodeId).add(res);

        // Hiển thị ngay khung hình đang có sẵn thay vì chờ khung tiếp theo
        const cached = latestFrames.get(nodeId);
        if (cached && cached.buffer) {
            writeMjpegFrame(res, cached.buffer);
        } else {
            mediaRepo.getLatestMedia(nodeId).then((media) => {
                if (media && media.binary_data && !res.writableEnded) {
                    writeMjpegFrame(res, media.binary_data);
                }
            }).catch(() => {});
        }

        req.on('close', () => {
            const set = mjpegClients.get(nodeId);
            if (set) set.delete(res);
        });
    });

    /**
     * GET /api/camera/:nodeId/latest
     * Ưu tiên trả khung hình mới nhất từ bộ nhớ đệm RAM (<1ms), dự phòng đọc từ PostgreSQL
     */
    router.get('/:nodeId/latest', async (req, res) => {
        try {
            const cached = latestFrames.get(req.params.nodeId);
            if (cached && cached.buffer) {
                res.setHeader('Content-Type', cached.mimeType || 'image/jpeg');
                res.setHeader('Cache-Control', 'no-store');
                return res.send(cached.buffer);
            }

            const media = await mediaRepo.getLatestMedia(req.params.nodeId);
            if (!media) return res.status(404).json({ ok: false, error: 'Chưa có dữ liệu camera trong DB' });

            res.setHeader('Content-Type', media.mime_type);
            res.setHeader('Cache-Control', 'no-store');
            return res.send(media.binary_data);
        } catch (err) {
            return res.status(500).json({ ok: false, error: err.message });
        }
    });

    /**
     * GET /api/camera/:nodeId/history?limit=20
     * Lấy danh sách lịch sử ảnh/video lưu trong PostgreSQL
     */
    router.get('/:nodeId/history', async (req, res) => {
        try {
            const items = await mediaRepo.listMedia(req.params.nodeId, req.query.limit);
            return res.json({ ok: true, count: items.length, items });
        } catch (err) {
            return res.status(500).json({ ok: false, error: err.message });
        }
    });

    /**
     * GET /api/camera/media/:id
     * Xem trực tiếp ảnh/video theo ID trong PostgreSQL
     */
    router.get('/media/:id', async (req, res) => {
        try {
            const media = await mediaRepo.getMediaById(Number(req.params.id));
            if (!media) return res.status(404).json({ ok: false, error: 'Không tìm thấy bản ghi' });

            res.setHeader('Content-Type', media.mime_type);
            return res.send(media.binary_data);
        } catch (err) {
            return res.status(500).json({ ok: false, error: err.message });
        }
    });

    return router;
};