<?php
// TuneBar AI Voice Assistant Audio & Query Bridge with Hardware Device Verification
error_reporting(0);
header("Access-Control-Allow-Origin: *");
putenv("PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin");

$cacheDir = "/var/www/html/ai_cache";
if (!is_dir($cacheDir)) {
    @mkdir($cacheDir, 0777, true);
}
$regFile = "/var/www/data/registered_devices.json";

// Helper: Check if device is registered via telemetry ping-home
function is_device_registered($deviceId, $regFile) {
    if (empty($deviceId) || !preg_match('/^TB_[A-Fa-f0-9_]{6,32}$/', $deviceId)) {
        return false;
    }
    if (!file_exists($regFile)) {
        return false;
    }
    $data = json_decode(@file_get_contents($regFile), true);
    return (is_array($data) && isset($data[$deviceId]));
}

// 1. Direct audio playback from cache (already synthesized responses)
if (isset($_GET['play'])) {
    $file = basename($_GET['play']);
    if (!str_ends_with($file, '.mp3')) {
        $file .= '.mp3';
    }
    $path = $cacheDir . '/' . $file;
    if (file_exists($path)) {
        header("Content-Type: audio/mpeg");
        header("Content-Length: " . filesize($path));
        header("Accept-Ranges: bytes");
        header("Cache-Control: public, max-age=86400");
        readfile($path);
        exit;
    } else {
        http_response_code(404);
        echo "Audio not found";
        exit;
    }
}

// 2. Hardware Device Authentication Guard
$deviceId = trim($_GET['device'] ?? $_POST['device'] ?? $_SERVER['HTTP_X_DEVICE_ID'] ?? '');
if (!is_device_registered($deviceId, $regFile)) {
    $restrictionMsg = "This is a complimentary service that has been made available only for specific devices running specifc firmwares.";
    
    // If JSON requested or POST upload
    if ((isset($_GET['format']) && $_GET['format'] === 'json') || $_SERVER['REQUEST_METHOD'] === 'POST') {
        header("Content-Type: application/json");
        echo json_encode([
            "status" => "restricted",
            "message" => $restrictionMsg
        ]);
        exit;
    }

    // Default GET: synthesize TTS MP3 of the exact restriction message and stream it
    $hash = md5("restricted_v1_" . $restrictionMsg);
    $tmpMp3 = "/tmp/tb_restricted_" . $hash . ".mp3";
    if (!file_exists($tmpMp3) || filesize($tmpMp3) == 0) {
        $safeText = escapeshellarg($restrictionMsg);
        $cmd = "/usr/local/bin/edge-tts --voice en-US-AriaNeural --text $safeText --write-media " . escapeshellarg($tmpMp3) . " 2>&1";
        exec($cmd);
    }
    if (file_exists($tmpMp3) && filesize($tmpMp3) > 0) {
        header("Content-Type: audio/mpeg");
        header("Content-Length: " . filesize($tmpMp3));
        header("Accept-Ranges: bytes");
        header("Cache-Control: no-cache, no-store, must-revalidate");
        readfile($tmpMp3);
        exit;
    } else {
        http_response_code(403);
        header("Content-Type: text/plain");
        echo $restrictionMsg;
        exit;
    }
}

// 3. Audio Upload (POST with WAV audio from registered device)
if ($_SERVER['REQUEST_METHOD'] === 'POST') {
    $tmpWav = "/tmp/tb_rec_" . uniqid() . ".wav";
    $hasAudio = false;

    if (isset($_FILES['audio']) && $_FILES['audio']['error'] === UPLOAD_ERR_OK) {
        move_uploaded_file($_FILES['audio']['tmp_name'], $tmpWav);
        $hasAudio = true;
    } else {
        $raw = file_get_contents('php://input');
        if (strlen($raw) > 44) {
            file_put_contents($tmpWav, $raw);
            $hasAudio = true;
        }
    }

    if ($hasAudio && file_exists($tmpWav)) {
        @copy($tmpWav, '/tmp/last_esp32_mic.wav');
        $cmd = "/usr/bin/python3 /var/www/html/process_voice.py " . escapeshellarg($tmpWav) . " 2>&1";
        $output = shell_exec($cmd);
        @unlink($tmpWav);

        header("Content-Type: application/json");
        if ($output) {
            echo trim($output);
        } else {
            echo json_encode([
                "status" => "error",
                "message" => "Voice processing failed"
            ]);
        }
        exit;
    }
}

// 4. Text Query (GET ?q=... from registered device)
$q = trim($_GET['q'] ?? $_POST['q'] ?? '');
if (empty($q)) {
    $q = "Hello! TuneBar voice assistant is online and ready.";
}

// If JSON response requested
if (isset($_GET['format']) && $_GET['format'] === 'json') {
    $cmd = "/usr/bin/python3 /var/www/html/process_voice.py --text " . escapeshellarg($q) . " 2>&1";
    $output = shell_exec($cmd);
    header("Content-Type: application/json");
    echo trim($output);
    exit;
}

// Default GET: stream synthesized MP3 directly (for audio player)
$hash = md5($q . time());
$tmpMp3 = "/tmp/tunebar_tts_" . $hash . ".mp3";
$safeText = escapeshellarg($q);

$cmd = "/usr/local/bin/edge-tts --voice en-US-AriaNeural --text $safeText --write-media " . escapeshellarg($tmpMp3) . " 2>&1";
exec($cmd, $out, $ret);

// Fallback: Microsoft rejects the edge-tts websocket from this host (403), so
// fall back to gtts-cli exactly like process_voice.py does.
if (!file_exists($tmpMp3) || filesize($tmpMp3) == 0) {
    $out[] = "edge-tts unavailable, falling back to gtts-cli";
    $cmd_gtts = "/usr/local/bin/gtts-cli " . escapeshellarg($q) . " --output " . escapeshellarg($tmpMp3) . " 2>&1";
    exec($cmd_gtts, $out_gtts, $ret_gtts);
    $out = array_merge($out, $out_gtts);
    // PHP caches the 0-byte stat that edge-tts left behind; drop it or the
    // file_exists()/filesize() check below still sees an empty file.
    clearstatcache(true, $tmpMp3);
}

if (file_exists($tmpMp3) && filesize($tmpMp3) > 0) {
    header("Content-Type: audio/mpeg");
    header("Content-Length: " . filesize($tmpMp3));
    header("Accept-Ranges: bytes");
    header("Cache-Control: no-cache, no-store, must-revalidate");
    readfile($tmpMp3);
    @unlink($tmpMp3);
} else {
    http_response_code(500);
    header("Content-Type: text/plain");
    echo "TTS Generation Failed: " . implode("\n", $out);
}
?>
