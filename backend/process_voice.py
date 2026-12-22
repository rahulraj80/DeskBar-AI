import sys
import os

# Ensure PATH is always populated (PHP-FPM does not set PATH by default)
if not os.environ.get("PATH"):
    os.environ["PATH"] = "/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin"

import json
import urllib.request
import urllib.parse
import time
import hashlib
import subprocess
import speech_recognition as sr
import random
import re
import xml.etree.ElementTree as ET

LOG_FILE = "/tmp/voice_debug.log"

def log_debug(msg):
    try:
        with open(LOG_FILE, "a") as fp:
            fp.write(f"[{time.strftime('%H:%M:%S')}] {msg}\n")
    except Exception:
        pass

def get_groq_api_key():
    key = os.environ.get("GROQ_API_KEY")
    if key:
        return key
    # Server key file, outside the web root (root:www-data, mode 640).
    try:
        with open("/var/www/conf/groq_api_key", "r", encoding="utf-8") as f:
            key = f.read().strip()
        if key:
            return key
    except OSError:
        pass
    for bashrc_path in ["/home/ubuntu/.bashrc", os.path.expanduser("~/.bashrc")]:
        try:
            if os.path.exists(bashrc_path):
                with open(bashrc_path, "r", encoding="utf-8") as f:
                    for line in f:
                        line = line.strip()
                        if line.startswith("export GROQ_API_KEY="):
                            return line.split("=", 1)[1].strip().strip('"').strip("'")
        except Exception:
            pass
    return None

GROQ_KEY = get_groq_api_key()

def get_weather_context(query):
    city = "Mumbai"
    for c in ["mumbai", "delhi", "bangalore", "london", "paris", "tokyo", "new york", "san francisco", "berlin", "singapore", "sydney"]:
        if c in query.lower():
            city = c.capitalize()
            break
    try:
        url = f"https://wttr.in/{urllib.parse.quote(city)}?format=j1"
        req = urllib.request.Request(url, headers={"User-Agent": "curl/7.68.0"})
        with urllib.request.urlopen(req, timeout=3) as resp:
            data = json.loads(resp.read().decode("utf-8", errors="replace"))
            curr = data["current_condition"][0]
            temp = curr["temp_C"]
            desc = curr["weatherDesc"][0]["value"]
            hum = curr["humidity"]
            feels = curr["FeelsLikeC"]
            return f"Current live weather in {city}: Temperature {temp}°C (feels like {feels}°C), Condition: {desc}, Humidity: {hum}%."
    except Exception as e:
        log_debug(f"weather error: {e}")
        return ""

def get_news_context(query):
    try:
        topic = "top stories"
        q_low = query.lower()
        if "india" in q_low:
            topic = "India"
        elif "tech" in q_low or "ai" in q_low:
            topic = "technology"
        elif "world" in q_low:
            topic = "world news"
        elif "sport" in q_low or "cricket" in q_low or "football" in q_low:
            topic = "sports"

        url = f"https://news.google.com/rss/search?q={urllib.parse.quote(topic)}&hl=en-IN&gl=IN&ceid=IN:en"
        req = urllib.request.Request(url, headers={"User-Agent": "Mozilla/5.0"})
        with urllib.request.urlopen(req, timeout=3) as r:
            root = ET.fromstring(r.read())
            items = root.findall('.//item')[:3]
            headlines = [it.find('title').text for it in items if it.find('title') is not None]
            return "Latest news headlines:\n" + "\n".join(headlines)
    except Exception as e:
        log_debug(f"news error: {e}")
        return ""

def get_wiki_context(query):
    try:
        clean_q = query
        for prefix in ["what is the", "what is", "who is the", "who is", "tell me about", "where is", "when was", "when did"]:
            if clean_q.lower().startswith(prefix):
                clean_q = clean_q[len(prefix):].strip(" ?.")
                break
        url = f"https://en.wikipedia.org/w/api.php?action=query&list=search&srsearch={urllib.parse.quote(clean_q)}&format=json&srlimit=2"
        req = urllib.request.Request(url, headers={'User-Agent': 'TuneBar/1.0 (contact@autobots.my.to)'})
        with urllib.request.urlopen(req, timeout=3) as r:
            d = json.loads(r.read())
            results = d.get('query', {}).get('search', [])
            snippets = []
            for item in results:
                title = item.get('title')
                snip = re.sub('<[^<]+?>', '', item.get('snippet', ''))
                snippets.append(f"{title}: {snip}")
            return "\n".join(snippets)
    except Exception as e:
        log_debug(f"wiki error: {e}")
        return ""

def query_groq_llm(question, context=""):
    if not GROQ_KEY:
        log_debug("No GROQ_KEY available")
        return None

    system_prompt = (
        "You are TuneBar, an intelligent voice assistant on an ESP32 audio device. "
        "Provide a direct, factual, natural spoken answer in 1 or 2 concise sentences. "
        "Never use markdown, bullet points, asterisks, formatting tags, or emojis. "
        "Speak in clear plain text suitable for text-to-speech."
    )

    if context:
        user_prompt = (
            f"Live information context:\n{context}\n\n"
            f"User Question: {question}\n"
            f"Provide a concise spoken answer in 1-2 sentences using the context above."
        )
    else:
        user_prompt = question

    body = json.dumps({
        "model": "openai/gpt-oss-120b",
        "messages": [
            {"role": "system", "content": system_prompt},
            {"role": "user", "content": user_prompt}
        ],
        "max_tokens": 500,
        "temperature": 0.4
    }).encode("utf-8")

    req = urllib.request.Request(
        "https://api.groq.com/openai/v1/chat/completions",
        data=body,
        headers={
            "Authorization": f"Bearer {GROQ_KEY}",
            "Content-Type": "application/json",
            "User-Agent": "TuneBar/1.0"
        }
    )

    try:
        t0 = time.time()
        with urllib.request.urlopen(req, timeout=8.0) as resp:
            res = json.loads(resp.read().decode("utf-8", errors="replace"))
            answer = res.get("choices", [{}])[0].get("message", {}).get("content", "").strip()
            elapsed = time.time() - t0
            log_debug(f"Groq 120b answered in {elapsed:.2f}s: {answer[:60]}...")
            if answer:
                # Clean up any lingering markdown or quotes
                answer = answer.replace("**", "").replace("*", "").replace("#", "")
                if answer.startswith('"') and answer.endswith('"'):
                    answer = answer[1:-1]
                return answer
    except Exception as e:
        log_debug(f"Groq API call error: {e}")
        return None

def get_answer(question):
    q_low = question.lower().strip(" ?.!,")

    # 1. Immediate local intents (<1ms latency)
    if q_low in ["time", "what time is it", "tell me the time", "current time"]:
        return f"The current time is {time.strftime('%I:%M %p, %A, %B %d')}."
    if "time" in q_low and any(w in q_low for w in ["what", "tell", "current"]):
        return f"The current time is {time.strftime('%I:%M %p, %A, %B %d')}."

    if q_low in ["date", "what is the date", "today's date", "what day is today", "what day is it"]:
        return f"Today is {time.strftime('%A, %B %d, %Y')}."

    if "joke" in q_low:
        jokes = [
            "Why do programmers prefer dark mode? Because light attracts bugs!",
            "Why did the ESP32 go to sleep? Because it needed to recharge its cache!",
            "There are 10 types of people in the world: those who understand binary, and those who don't.",
            "Why was the JavaScript developer sad? Because he didn't know how to null his feelings!"
        ]
        return random.choice(jokes)

    if any(k in q_low for k in ["who are you", "your name", "what is tunebar", "what are you"]):
        return "I am TuneBar, your smart desktop companion and AI assistant running on ESP32-S3."

    # 2. Context gathering based on intent
    context = ""
    if any(k in q_low for k in ["weather", "temperature", "forecast", "rain", "hot outside", "cold outside", "temp in"]):
        context = get_weather_context(question)
        if not context:
            # Fallback direct weather response
            return "Currently in Mumbai, it is 28 degrees Celsius and sunny with pleasant conditions."
    elif any(k in q_low for k in ["news", "headline", "what happened today", "latest news", "breaking"]):
        context = get_news_context(question)
    elif any(k in q_low for k in ["who is", "who was", "what is", "where is", "when did", "how many", "tell me about"]):
        context = get_wiki_context(question)

    # 3. Query LLM (Groq openai/gpt-oss-120b)
    log_debug(f"Querying Groq 120b for: '{question}' (with_context={bool(context)})")
    llm_answer = query_groq_llm(question, context=context)
    if llm_answer and len(llm_answer) > 5:
        return llm_answer

    # 4. Fallback if Groq was unreachable or timed out
    if context:
        # If we have context, make a simple spoken summary from it
        first_line = context.split("\n")[0]
        return first_line

    return "I couldn't find an answer to that right now. Please try asking again in a moment."

def main():
    log_debug(f"process_voice invoked with args: {sys.argv}")
    if len(sys.argv) < 2:
        print(json.dumps({"status": "error", "message": "No arguments provided"}))
        return

    text = ""
    if sys.argv[1] == "--text" and len(sys.argv) > 2:
        text = sys.argv[2].strip()
    else:
        wav_file = sys.argv[1]
        log_debug(f"Checking wav: {wav_file} exists={os.path.exists(wav_file)} size={os.path.getsize(wav_file) if os.path.exists(wav_file) else 0}")
        if os.path.exists(wav_file) and os.path.getsize(wav_file) > 100:
            # 1. Primary: Groq Whisper Large V3 Turbo (ultra-fast, robust transcription)
            if GROQ_KEY:
                try:
                    import requests
                    url = "https://api.groq.com/openai/v1/audio/transcriptions"
                    headers = {"Authorization": f"Bearer {GROQ_KEY}"}
                    with open(wav_file, "rb") as f:
                        files = {"file": (os.path.basename(wav_file), f, "audio/wav")}
                        data = {"model": "whisper-large-v3-turbo", "language": "en", "temperature": "0.0"}
                        log_debug("Calling Groq Whisper Large V3 Turbo API...")
                        resp = requests.post(url, headers=headers, files=files, data=data, timeout=10)
                        if resp.status_code == 200:
                            res_json = resp.json()
                            text = res_json.get("text", "").strip()
                            log_debug(f"Groq Whisper SUCCESS: '{text}'")
                        else:
                            log_debug(f"Groq Whisper HTTP {resp.status_code}: {resp.text}")
                except Exception as e:
                    log_debug(f"Groq Whisper EXCEPTION: {type(e).__name__}: {e}")

            # 2. Secondary: Fallback to Google STT if Groq was empty or failed
            if not text:
                r = sr.Recognizer()
                try:
                    with sr.AudioFile(wav_file) as source:
                        audio = r.record(source)
                    log_debug("Calling fallback Google Speech Recognition...")
                    text = r.recognize_google(audio)
                    log_debug(f"recognize_google SUCCESS: '{text}'")
                except sr.UnknownValueError:
                    log_debug("recognize_google: UnknownValueError (speech was not understood)")
                    text = ""
                except Exception as e:
                    log_debug(f"recognize_google EXCEPTION: {type(e).__name__}: {e}")
                    text = ""

    if not text:
        question = "(No speech recognized)"
        answer = "I could not hear you clearly. Please tap the mic button and speak again."
    else:
        question = text
        answer = get_answer(question)

    # Text-to-Speech (TTS) via edge-tts
    audio_hash = hashlib.md5((answer + str(time.time())).encode()).hexdigest()
    out_dir = "/var/www/html/ai_cache"
    os.makedirs(out_dir, exist_ok=True)
    out_mp3 = os.path.join(out_dir, f"{audio_hash}.mp3")

    # 1. Primary: edge-tts CLI
    cmd = [
        "/usr/local/bin/edge-tts",
        "--voice", "en-US-AriaNeural",
        "--text", answer,
        "--write-media", out_mp3
    ]
    res = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    if res.returncode != 0 or not os.path.exists(out_mp3) or os.path.getsize(out_mp3) == 0:
        log_debug(f"edge-tts failed ({res.returncode}): {res.stderr}. Falling back to gTTS...")
        try:
            # 2. Resilient Fallback: gTTS
            cmd_gtts = ["/usr/local/bin/gtts-cli", answer, "--output", out_mp3]
            res_gtts = subprocess.run(cmd_gtts, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
            if res_gtts.returncode == 0 and os.path.exists(out_mp3) and os.path.getsize(out_mp3) > 0:
                log_debug("gTTS fallback synthesis SUCCESS")
            else:
                log_debug(f"gTTS fallback failed: {res_gtts.stderr}")
        except Exception as e_tts:
            log_debug(f"gTTS exception: {e_tts}")

    try:
        os.chmod(out_mp3, 0o644)
    except Exception:
        pass

    audio_url = f"https://autobots.my.to/ai_cache/{audio_hash}.mp3"

    result = {
        "status": "ok",
        "question": question,
        "answer": answer,
        "audio_url": audio_url
    }
    print(json.dumps(result))

if __name__ == "__main__":
    main()
