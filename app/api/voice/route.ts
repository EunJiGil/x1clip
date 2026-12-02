// ATOM Echo -> 16kHz 16-bit mono PCM 업로드
// 응답: 24kHz 16-bit mono PCM (TTS) 스트림
import { askAgent, pcmToWav, transcribe, ttsPcmStream } from "@/lib/openai";
import { addLogEntry, requestCapture, setActivity, store, waitForFrameAfter } from "@/lib/store";
import { matchedAsins } from "@/lib/amazon";
import { addToAmazonCart } from "@/lib/amazonAgent";

const IN_RATE = 16000;

/** 마이크 소리 크기 (16-bit PCM): 말소리 rms 1000~5000이면 적당, 수백이면 작음, clip이 많으면 너무 큼 */
function audioLevel(pcm: Buffer) {
  const n = Math.floor(pcm.length / 2);
  if (!n) return "";
  let peak = 0;
  let sumSq = 0;
  let sum = 0;
  let clip = 0;
  for (let i = 0; i < n; i++) {
    const v = pcm.readInt16LE(i * 2);
    const a = Math.abs(v);
    if (a > peak) peak = a;
    if (a >= 32767) clip++;
    sumSq += v * v;
    sum += v;
  }
  return `peak=${peak} rms=${Math.round(Math.sqrt(sumSq / n))} dc=${Math.round(sum / n)} clip=${clip}`;
}

export async function POST(request: Request) {
  const t0 = Date.now();
  // 버튼을 누르자마자(녹음 시작 시점) 카메라에게 촬영 요청
  requestCapture();
  setActivity("listening");
  let reply = "Sorry, something went wrong.";
  try {
    const pcm = Buffer.from(await request.arrayBuffer());
    setActivity("thinking");
    console.log(`[voice] ${pcm.length} bytes (${(pcm.length / 2 / IN_RATE).toFixed(1)}s) ${audioLevel(pcm)}`);
    if (process.env.NODE_ENV === "development") {
      // 마이크 디버깅용: 마지막 녹음을 임시 폴더에 저장
      const { writeFile } = await import("node:fs/promises");
      const { join } = await import("node:path");
      const { tmpdir } = await import("node:os");
      const file = join(tmpdir(), "x1-last-voice.wav");
      await writeFile(file, pcmToWav(pcm, IN_RATE)).catch(() => {});
    }

    if (pcm.length < IN_RATE * 2 * 0.3) {
      reply = "I didn't catch that. Hold the button while you speak.";
    } else {
      const transcript = await transcribe(pcmToWav(pcm, IN_RATE));
      console.log(`[voice] STT: "${transcript}" (+${Date.now() - t0}ms)`);
      if (!transcript) {
        reply = "I didn't catch that. Please try again.";
      } else {
        // 이번 버튼 누름 때 찍힌 사진 (보통 이미 도착해 있음, 최대 3초 더 기다림)
        const frame = await waitForFrameAfter(t0, 3000);
        // 최근 10분 안의 대화 4턴까지 기억
        const history = store.log
          .filter((e) => Date.now() - e.at < 10 * 60_000)
          .slice(0, 4)
          .reverse()
          .map((e) => ({ user: e.transcript, assistant: e.reply }));
        const result = await askAgent(transcript, frame?.jpeg ?? null, history, store.cart);
        reply = result.reply;
        console.log(`[voice] reply: "${reply}" image=${!!frame} (+${Date.now() - t0}ms)`);

        addLogEntry(
          {
            id: crypto.randomUUID(),
            at: Date.now(),
            transcript,
            reply,
            hadImage: !!frame,
            foods: result.foods,
            totalKcal: result.total_kcal,
            ingredients: result.ingredients,
            amazon: result.amazon,
          },
          frame?.jpeg ?? null,
        );
        for (const raw of result.ingredients) {
          const item = raw.trim().toLowerCase();
          if (item && !store.cart.includes(item)) store.cart.push(item);
        }
        if (result.amazon) {
          console.log("[voice] -> Amazon auto-add");
          void addToAmazonCart(matchedAsins(store.cart));
        }
      }
    }
  } catch (err) {
    console.error("[voice] error", err);
  }
  setActivity("idle");

  try {
    const audio = await ttsPcmStream(reply);
    return new Response(audio, {
      headers: { "Content-Type": "audio/pcm", "X-Sample-Rate": "24000" },
    });
  } catch (err) {
    console.error("[voice] TTS error", err);
    return new Response("tts error", { status: 500 });
  }
}
