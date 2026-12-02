import { redirect } from "next/navigation";

// The device server has no landing page; open the live dashboard.
export default function Home() {
  redirect("/dashboard");
}
