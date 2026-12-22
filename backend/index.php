<?php
/**
 * Device homepage for autobots.my.to. Content is rendered live from the
 * GitHub README so the site always matches the repo (cached 5 min,
 * stale-cache fallback when GitHub is unreachable).
 */

header('Cache-Control: no-store');

require_once __DIR__ . '/assets/parsedown/Parsedown.php';

const REPO = 'rahulraj80/TuneBar';
const BRANCH = 'main';
const CACHE_DIR = '/tmp/tb-homepage';

/** Fetch $url with a $ttl-second disk cache; serves stale data if GitHub fails. */
function fetch_cached($url, $ttl)
{
    $key = CACHE_DIR . '/' . md5($url) . '.json';
    if (file_exists($key) && time() - filemtime($key) < $ttl) {
        $d = json_decode((string)file_get_contents($key), true);
        if (is_array($d) && isset($d['body'])) {
            return ['ok' => true, 'body' => $d['body'], 'stale' => false];
        }
    }
    $ctx = stream_context_create(['http' => ['timeout' => 6, 'header' => "User-Agent: tunebar-homepage\r\n"]]);
    $body = @file_get_contents($url, false, $ctx);
    if ($body !== false && $body !== '') {
        @mkdir(CACHE_DIR, 0755, true);
        file_put_contents($key, json_encode(['body' => $body]), LOCK_EX);
        return ['ok' => true, 'body' => $body, 'stale' => false];
    }
    if (file_exists($key)) {
        $d = json_decode((string)file_get_contents($key), true);
        if (is_array($d) && isset($d['body'])) {
            return ['ok' => true, 'body' => $d['body'], 'stale' => true];
        }
    }
    return ['ok' => false];
}

$readme_html = '';
$note = '';
$fetched = fetch_cached('https://raw.githubusercontent.com/' . REPO . '/' . BRANCH . '/README.md', 300);
if ($fetched['ok']) {
    $pd = new Parsedown();
    $html = $pd->text($fetched['body']);

    // Trust boundary: repo is ours, still strip scripts and inline handlers.
    $html = preg_replace('#<script\b[^>]*>.*?</script>#is', '', $html);
    $html = preg_replace('/\son\w+\s*=\s*"[^"]*"/i', '', $html);
    $html = preg_replace("/\son\w+\s*=\s*'[^']*'/i", '', $html);

    // GitHub-compatible heading ids so the README's Quick Navigation anchors work.
    $html = preg_replace_callback('/<h([1-6])>(.*?)<\/h\1>/s', function ($m) {
        $text = trim(html_entity_decode(strip_tags($m[2]), ENT_QUOTES, 'UTF-8'));
        $id = preg_replace('/[^\p{L}\p{N}\s\-]/u', '', mb_strtolower($text));
        $id = str_replace(' ', '-', $id);
        return '<h' . $m[1] . ' id="' . $id . '">' . $m[2] . '</h' . $m[1] . '>';
    }, $html);

    // Relative images -> raw.githubusercontent, relative links -> github blob pages.
    $raw = 'https://raw.githubusercontent.com/' . REPO . '/' . BRANCH . '/';
    $blob = 'https://github.com/' . REPO . '/blob/' . BRANCH . '/';
    $html = preg_replace('/(<img\b[^>]*?\bsrc=")(?!https?:|data:|#|\/\/)/i', '$1' . $raw, $html);
    $html = preg_replace('/(<a\b[^>]*?\bhref=")(?!https?:|data:|#|mailto:|\/\/)/i', '$1' . $blob, $html);

    $readme_html = $html;
    if ($fetched['stale']) {
        $note = 'GitHub unreachable - showing the last cached README.';
    }
} else {
    $note = 'Could not fetch the README from GitHub right now.';
}
?>
<!DOCTYPE html>
<html lang="en">
<head>
    <meta charset="utf-8">
    <title>TuneBar &mdash; device homepage</title>
    <meta name="viewport" content="width=device-width, initial-scale=1">
    <script>(function(){try{var t=localStorage.getItem('tb-theme')||'dark';document.documentElement.setAttribute('data-theme',t);}catch(e){}})();</script>
    <style>
        :root { color-scheme: dark; --bg:#0b0f19; --fg:#e2e8f0; --card:#131b2e; --border:#1e293b; --link:#00d2ff; --muted:#94a3b8; --code-bg:#0f172a; }
        :root[data-theme="light"] { color-scheme: light; --bg:#f4f6fa; --fg:#1a2233; --card:#ffffff; --border:#d7dce6; --link:#0b57d0; --muted:#5b6472; --code-bg:#eef1f6; }
        * { box-sizing: border-box; }
        body { margin:0; background:var(--bg); color:var(--fg); font-family:-apple-system,"Segoe UI",Roboto,sans-serif; }
        .topbar { position:sticky; top:0; display:flex; align-items:center; gap:1.1rem; padding:0.6rem 1.25rem; background:var(--card); border-bottom:1px solid var(--border); z-index:10; }
        .topbar .brand { font-weight:700; font-size:1.05rem; color:var(--fg); text-decoration:none; white-space:nowrap; }
        .topbar nav { display:flex; gap:0.9rem; flex:1; flex-wrap:wrap; }
        .topbar nav a { color:var(--link); text-decoration:none; font-size:0.9rem; }
        .topbar nav a:hover { text-decoration:underline; }
        #themeBtn { border:1px solid var(--border); background:transparent; color:var(--fg); border-radius:6px; padding:3px 9px; cursor:pointer; font-size:0.95rem; }
        .wrap { max-width:980px; margin:0 auto; padding:1.1rem 1.25rem 2rem; }
        .hero { display:flex; align-items:center; gap:0.75rem; flex-wrap:wrap; margin:0.2rem 0 0.9rem; }
        .hero h1 { font-size:1.35rem; margin:0; }
        .hero .tag { color:var(--muted); font-size:0.9rem; flex:1; min-width:200px; }
        .btn { border:1px solid var(--border); background:var(--card); color:var(--link); text-decoration:none; padding:5px 12px; border-radius:6px; font-size:0.85rem; white-space:nowrap; }
        .btn:hover { border-color:var(--link); }
        .note { color:var(--muted); font-size:0.8rem; margin:0.5rem 0 1rem; }
        .card { background:var(--card); border:1px solid var(--border); border-radius:8px; padding:1.25rem; }
        .readme { line-height:1.55; font-size:0.95rem; overflow-wrap:anywhere; }
        .readme img { max-width:100%; height:auto; }
        .readme h1, .readme h2, .readme h3 { border-bottom:1px solid var(--border); padding-bottom:0.3rem; scroll-margin-top:64px; }
        .readme code { background:var(--code-bg); padding:1px 4px; border-radius:3px; font-size:0.85em; }
        .readme pre { background:var(--code-bg); padding:0.75rem; border-radius:6px; overflow-x:auto; }
        .readme pre code { padding:0; background:none; }
        .readme table { border-collapse:collapse; }
        .readme th, .readme td { border:1px solid var(--border); padding:4px 8px; }
        .readme a { color:var(--link); }
        .readme blockquote { border-left:3px solid var(--border); margin-left:0; padding-left:1rem; color:var(--muted); }
    </style>
</head>
<body>

<div class="topbar">
    <a class="brand" href="index.php">🎧 TuneBar</a>
    <nav>
        <a href="graph.php">Live graph</a>
        <a href="telemetry.php">Telemetry</a>
        <a href="login.php?next=%2Ftable.php">Admin</a>
        <a href="https://github.com/<?php echo REPO; ?>" target="_blank" rel="noopener">GitHub ↗</a>
    </nav>
    <button id="themeBtn" title="Toggle dark / light">☀️</button>
</div>

<div class="wrap">
    <div class="hero">
        <h1>🎧 TuneBar</h1>
        <span class="tag">Autonomous AI voice assistant & smart media bar on the Waveshare ESP32-S3-Touch-LCD-3.49</span>
        <a class="btn" href="graph.php">📊 Live graph</a>
        <a class="btn" href="https://github.com/<?php echo REPO; ?>" target="_blank" rel="noopener">Source ↗</a>
    </div>

    <?php if ($note !== ''): ?><p class="note">⚠ <?php echo htmlspecialchars($note); ?></p><?php endif; ?>

    <div class="card readme">
        <?php
        if ($readme_html !== '') {
            echo $readme_html;
        } else {
            echo '<p>Nothing to show right now &mdash; open <a href="https://github.com/' . REPO . '">the repo</a> directly.</p>';
        }
        ?>
    </div>

    <p class="note">This page is rendered live from the <a href="https://github.com/<?php echo REPO; ?>/blob/<?php echo BRANCH; ?>/README.md" target="_blank" rel="noopener">GitHub README</a> and refreshed every 5 minutes.</p>
</div>

<script>
const themeBtn = document.getElementById('themeBtn');
function themeIcon() {
    themeBtn.textContent = document.documentElement.getAttribute('data-theme') === 'dark' ? '☀️' : '🌙';
}
themeBtn.addEventListener('click', () => {
    const next = document.documentElement.getAttribute('data-theme') === 'dark' ? 'light' : 'dark';
    document.documentElement.setAttribute('data-theme', next);
    try { localStorage.setItem('tb-theme', next); } catch (e) {}
    themeIcon();
});
themeIcon();
</script>

</body>
</html>
