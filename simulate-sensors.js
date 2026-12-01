/**
 * Chuong trinh mo phong du lieu cam bien cho ESP32-CAM (va cac node trung gian) gui len Server
 * qua MQTT Adafruit IO (<AIO_USERNAME>/feeds/viewstreet.telemetry) + phan hoi ACK dieu khien tu xa.
 *
 * Cach chay:
 *   node simulate-sensors.js                          (mac dinh mo phong cho ESP32-CAM: node_98b78c)
 *   node simulate-sensors.js node_98b78c node_1       (mo phong nhieu node cung luc)
 *   node simulate-sensors.js --once                   (gui 1 dot du lieu roi thoat)
 */

const path = require('path');
require('dotenv').config({ path: path.join(__dirname, '.env') });
const mqtt = require('mqtt');

const AIO_USERNAME = (process.env.AIO_USERNAME || '').trim();
const AIO_KEY = (process.env.AIO_KEY || '').trim();

if (!AIO_USERNAME || !AIO_KEY) {
    console.error('[LOI] Thieu AIO_USERNAME hoac AIO_KEY trong file .env!');
    process.exit(1);
}

const rawArgs = process.argv.slice(2);
const runOnce = rawArgs.includes('--once');
const nodeIds = rawArgs.filter((a) => !a.startsWith('--'));
const TARGET_NODES = nodeIds.length > 0 ? nodeIds : ['node_98b78c'];

const TELEMETRY_TOPIC = `${AIO_USERNAME}/feeds/viewstreet.telemetry`;
const CONTROL_TOPIC = `${AIO_USERNAME}/feeds/viewstreet.control`;

// Tu dong gian cach >= 6 giay/goi de khong bao gio vuot gioi han 30 goi/phut cua Adafruit IO Free
const PUBLISH_INTERVAL_MS = Math.max(6000, TARGET_NODES.length * 3000);

const clamp = (val, min, max) => Math.min(max, Math.max(min, val));
const round1 = (val) => Math.round(val * 10) / 10;
const randDelta = (span) => (Math.random() * 2 - 1) * span;

// Khoi tao trang thai ban dau cho tung node mo phong
const nodeStates = new Map();
for (const id of TARGET_NODES) {
    nodeStates.set(id, {
        nodeId: id,
        temp: round1(29.5 + Math.random() * 3.5),
        humi: round1(62 + Math.random() * 14),
        light: Math.round(90 + Math.random() * 220),
        motion: 0,
        rain: 0,
        dust: round1(18 + Math.random() * 15),
        bat: Math.round(85 + Math.random() * 14),
        rssi: Math.round(-62 + Math.random() * 12),
        load: Math.round(22 + Math.random() * 20),
        mode: 'AUTO',
        ledLevel: 30,
        lightThreshold: 150,
        error: 'OK',
    });
}

function stepSimulation(st) {
    // Bien thien muot theo thoi gian thuc (Random Walk co gioi han)
    st.temp = round1(clamp(st.temp + randDelta(0.4), 24.0, 39.5));
    st.humi = round1(clamp(st.humi + randDelta(1.8), 45.0, 92.0));
    st.light = Math.round(clamp(st.light + randDelta(35), 15, 850));
    st.dust = round1(clamp(st.dust + randDelta(2.5), 8.0, 85.0));
    st.motion = Math.random() < 0.35 ? 1 : 0;
    st.rain = st.humi > 84 && Math.random() < 0.3 ? 1 : 0;
    st.rssi = Math.round(clamp(st.rssi + randDelta(3), -82, -42));
    st.load = Math.round(clamp(st.load + randDelta(5), 12, 75));

    // Pin giam nhe hoac sac lai khi ban ngay anh sang cao
    if (st.light > 400 && st.bat < 100 && Math.random() < 0.3) {
        st.bat = clamp(st.bat + 1, 15, 100);
    } else if (Math.random() < 0.1) {
        st.bat = clamp(st.bat - 1, 25, 100);
    }

    // Tinh do sang den duong theo dung thuat toan tren firmware ESP32-CAM
    const isDark = st.light < st.lightThreshold;
    if (st.mode === 'EMERGENCY') {
        st.ledLevel = 100;
    } else if (st.mode === 'ECO') {
        st.ledLevel = isDark ? (st.motion ? 70 : 15) : 0;
    } else if (st.mode === 'AUTO') {
        st.ledLevel = isDark ? (st.motion ? 100 : 30) : 0;
    }

    return {
        nodeId: st.nodeId,
        temp: st.temp,
        humi: st.humi,
        light: st.light,
        motion: st.motion,
        rain: st.rain,
        dust: st.dust,
        bat: st.bat,
        rssi: st.rssi,
        load: st.load,
        mode: st.mode,
        ledLevel: st.ledLevel,
        error: st.error,
    };
}

console.log('==============================================================');
console.log('  ESP32-CAM Sensor Telemetry Simulator -> Viewstreets Server');
console.log(`  Tai khoan Adafruit IO : ${AIO_USERNAME}`);
console.log(`  Feed Telemetry        : ${TELEMETRY_TOPIC}`);
console.log(`  Node mo phong         : ${TARGET_NODES.join(', ')}`);
console.log(`  Chu ky gui            : ${PUBLISH_INTERVAL_MS / 1000}s / dot`);
console.log('==============================================================');

const client = mqtt.connect('mqtts://io.adafruit.com:8883', {
    username: AIO_USERNAME,
    password: AIO_KEY,
    reconnectPeriod: 5000,
});

let cursor = 0;
let timer = null;

function publishNextBatch() {
    if (!client.connected) return;

    if (runOnce) {
        let pending = TARGET_NODES.length;
        for (const id of TARGET_NODES) {
            const payload = JSON.stringify(stepSimulation(nodeStates.get(id)));
            client.publish(TELEMETRY_TOPIC, payload, { qos: 0 }, (err) => {
                if (err) console.error(`[LOI] Gui ${id} that bai:`, err.message);
                else console.log(`[SIM -> SERVER] ${payload}`);
                if (--pending === 0) {
                    setTimeout(() => {
                        client.end(true);
                        process.exit(0);
                    }, 500);
                }
            });
        }
        return;
    }

    // Gui xoay vong tung node de phan bo deu goi tin tren Adafruit IO
    const id = TARGET_NODES[cursor % TARGET_NODES.length];
    cursor++;
    const payload = JSON.stringify(stepSimulation(nodeStates.get(id)));
    client.publish(TELEMETRY_TOPIC, payload, { qos: 0 }, (err) => {
        const ts = new Date().toLocaleTimeString('vi-VN');
        if (err) console.error(`[${ts}][LOI]`, err.message);
        else console.log(`[${ts}][SIM -> SERVER] ${payload}`);
    });
}

client.on('connect', () => {
    console.log('[MQTT] Da ket noi Adafruit IO thanh cong!');
    client.subscribe(CONTROL_TOPIC, (err) => {
        if (!err) console.log(`[MQTT] Dang lang nghe lenh dieu khien tu Server: ${CONTROL_TOPIC}`);
    });

    publishNextBatch();
    if (!runOnce && !timer) {
        const stepMs = Math.max(3000, Math.floor(PUBLISH_INTERVAL_MS / TARGET_NODES.length));
        timer = setInterval(publishNextBatch, stepMs);
    }
});

// Nhan lenh dieu khien tu Web Dashboard va phan hoi goi ACK y het ESP32-CAM that
client.on('message', (topic, messageBuffer) => {
    if (topic !== CONTROL_TOPIC) return;
    try {
        const msg = JSON.parse(messageBuffer.toString('utf8'));
        if (msg.type === 'ack') return;

        const targetId = msg.nodeId;
        const targets = targetId
            ? (nodeStates.has(targetId) ? [nodeStates.get(targetId)] : [])
            : Array.from(nodeStates.values());

        for (const st of targets) {
            const cfg = msg.type === 'sync' && msg.config ? msg.config : msg;
            if (cfg.mode) st.mode = cfg.mode;
            if (cfg.ledLevel !== undefined) st.ledLevel = clamp(Number(cfg.ledLevel) || 0, 0, 100);
            if (cfg.lightThreshold !== undefined) st.lightThreshold = Number(cfg.lightThreshold) || 150;

            console.log(`[SERVER -> SIM] Nhan lenh '${msg.command || msg.type}' cho ${st.nodeId}`);

            if (msg.cmdId) {
                const ack = JSON.stringify({
                    type: 'ack',
                    nodeId: st.nodeId,
                    cmdId: msg.cmdId,
                    ok: true,
                });
                client.publish(TELEMETRY_TOPIC, ack);
                console.log(`[SIM -> SERVER][ACK] ${ack}`);
            }
        }
    } catch {
        // Bo qua neu khong phai JSON
    }
});

client.on('error', (err) => {
    console.error('[MQTT] Loi ket noi:', err.message);
});

process.on('SIGINT', () => {
    console.log('\n[SIM] Dang dung chuong trinh mo phong...');
    if (timer) clearInterval(timer);
    client.end(true, () => process.exit(0));
});
