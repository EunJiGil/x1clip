// 웨이트리스트 이메일 저장
// - 배포(Vercel): Upstash Redis (KV_REST_API_URL / UPSTASH_REDIS_REST_URL 환경변수)
// - 로컬(Redis 없음): data/waitlist.json
import { connection } from "next/server";
import { promises as fs } from "node:fs";
import path from "node:path";
import { WAITLIST_FILE, WAITLIST_KEY, countWaitlist, getRedis, readWaitlistFile } from "@/lib/waitlist";

const EMAIL_RE = /^[^\s@]+@[^\s@]+\.[^\s@]+$/;

export async function POST(request: Request) {
  let email = "";
  try {
    const body = (await request.json()) as { email?: unknown };
    email = String(body.email ?? "").trim().toLowerCase();
  } catch {}
  if (!EMAIL_RE.test(email) || email.length > 254) {
    return Response.json({ ok: false, error: "Please enter a valid email." }, { status: 400 });
  }

  const at = new Date().toISOString();
  const redis = getRedis();
  if (redis) {
    await redis.hsetnx(WAITLIST_KEY, email, at);
  } else {
    const list = await readWaitlistFile();
    if (!list.some((e) => e.email === email)) {
      list.push({ email, at });
      await fs.mkdir(path.dirname(WAITLIST_FILE), { recursive: true });
      await fs.writeFile(WAITLIST_FILE, JSON.stringify(list, null, 2));
    }
  }
  return Response.json({ ok: true });
}

// 가입자 수만 공개
export async function GET() {
  await connection();
  const count = await countWaitlist();
  return Response.json({ count });
}
