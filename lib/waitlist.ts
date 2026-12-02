import { Redis } from "@upstash/redis";
import { cacheLife } from "next/cache";
import { promises as fs } from "node:fs";
import path from "node:path";

export const WAITLIST_KEY = "waitlist"; // hash: email -> 가입 시각
export const WAITLIST_FILE = path.join(process.cwd(), "data", "waitlist.json");

export type FileEntry = { email: string; at: string };

export function getRedis() {
  const url = process.env.KV_REST_API_URL ?? process.env.UPSTASH_REDIS_REST_URL;
  const token = process.env.KV_REST_API_TOKEN ?? process.env.UPSTASH_REDIS_REST_TOKEN;
  return url && token ? new Redis({ url, token }) : null;
}

export async function readWaitlistFile(): Promise<FileEntry[]> {
  try {
    return JSON.parse(await fs.readFile(WAITLIST_FILE, "utf8")) as FileEntry[];
  } catch {
    return [];
  }
}

export async function countWaitlist() {
  const redis = getRedis();
  return redis ? await redis.hlen(WAITLIST_KEY) : (await readWaitlistFile()).length;
}

/** 랜딩에 보여줄 가입자 수: 50 단위로 내림 (101 -> 100). 50명 미만이면 null (숨김). 1시간마다 갱신 */
export async function getWaitlistDisplayCount(): Promise<number | null> {
  "use cache";
  cacheLife("hours");
  try {
    const rounded = Math.floor((await countWaitlist()) / 50) * 50;
    return rounded >= 50 ? rounded : null;
  } catch {
    return null;
  }
}
