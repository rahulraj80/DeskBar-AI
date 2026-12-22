<?php
/**
 * login.php - admin login for the dashboard (table.php + graph.php admin mode).
 * Credentials: /var/www/conf/auth_config.php (bcrypt hash). Rate-limited by a
 * per-session failure counter; CSRF-protected.
 */

require_once '/var/www/conf/auth.php';

auth_session_start();
if (auth_is_admin()) {
    header('Location: ' . auth_safe_next($_GET['next'] ?? ($_POST['next'] ?? ''), '/'));
    exit;
}

$_SESSION['login_fails'] = isset($_SESSION['login_fails']) ? (int)$_SESSION['login_fails'] : 0;
if (empty($_SESSION['csrf'])) {
    $_SESSION['csrf'] = bin2hex(random_bytes(16));
}

$err = '';
if ($_SERVER['REQUEST_METHOD'] === 'POST') {
    if (!hash_equals($_SESSION['csrf'], (string)($_POST['csrf'] ?? ''))) {
        $err = 'Session expired - please try again.';
    } else {
        if ($_SESSION['login_fails'] >= 5) {
            sleep(min(5, $_SESSION['login_fails'] - 4));
        }
        $cfg = auth_config();
        $ok = hash_equals((string)$cfg['user'], (string)($_POST['user'] ?? ''))
            && password_verify((string)($_POST['pass'] ?? ''), (string)$cfg['hash']);
        if ($ok) {
            session_regenerate_id(true);
            $_SESSION['tb_admin'] = true;
            unset($_SESSION['login_fails']);
            header('Location: ' . auth_safe_next($_POST['next'] ?? '', '/'));
            exit;
        }
        $_SESSION['login_fails']++;
        sleep(1);
        $err = 'Wrong username or password.';
    }
}
$next = htmlspecialchars(auth_safe_next($_GET['next'] ?? '', ''), ENT_QUOTES);
$csrf = htmlspecialchars($_SESSION['csrf'], ENT_QUOTES);
?>
<!DOCTYPE html>
<html lang="en">
<head>
    <meta charset="utf-8">
    <title>Dashboard Login</title>
    <meta name="viewport" content="width=device-width, initial-scale=1">
    <style>
        body { font-family: -apple-system, BlinkMacSystemFont, "Segoe UI", Roboto, sans-serif; margin: 0;
               min-height: 100vh; display: flex; align-items: center; justify-content: center;
               background: #0b0f19; color: #e2e8f0; }
        .card { background: #131b2e; border: 1px solid #1e293b; border-radius: 10px; padding: 2rem; width: 320px; }
        h1 { font-size: 1.2rem; color: #00d2ff; margin: 0 0 1rem; }
        label { display: block; font-size: 0.8rem; color: #94a3b8; margin: 0.75rem 0 0.25rem; }
        input { width: 100%; box-sizing: border-box; padding: 8px 10px; border-radius: 6px; border: 1px solid #1e293b;
                background: #0f172a; color: #e2e8f0; font-size: 0.9rem; }
        button { margin-top: 1.25rem; width: 100%; padding: 9px; border: none; border-radius: 6px;
                 background: #00d2ff; color: #04141c; font-weight: bold; font-size: 0.9rem; cursor: pointer; }
        button:hover { background: #33ddff; }
        .err { background: #450a0a; border: 1px solid #7f1d1d; color: #fca5a5; padding: 0.6rem;
               border-radius: 6px; font-size: 0.85rem; margin-bottom: 0.75rem; }
        .back { display: block; text-align: center; margin-top: 1rem; color: #94a3b8; font-size: 0.8rem;
                text-decoration: none; }
        .back:hover { color: #00d2ff; }
    </style>
</head>
<body>
    <div class="card">
        <h1>🎧 TuneBar Dashboard</h1>
        <?php if ($err): ?><div class="err"><?php echo htmlspecialchars($err); ?></div><?php endif; ?>
        <form method="post" autocomplete="off">
            <input type="hidden" name="csrf" value="<?php echo $csrf; ?>">
            <input type="hidden" name="next" value="<?php echo $next; ?>">
            <label for="user">Username</label>
            <input id="user" name="user" required autofocus>
            <label for="pass">Password</label>
            <input id="pass" name="pass" type="password" required>
            <button type="submit">Sign in</button>
        </form>
        <a class="back" href="/">&larr; back to homepage</a>
    </div>
</body>
</html>
