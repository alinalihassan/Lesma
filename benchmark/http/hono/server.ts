// The Hono side of benchmark/http/run.sh (bun-http-framework-benchmark's routes).
import { Hono } from "hono";

const app = new Hono();
app.get("/", (c) => c.text("Hi"));
app.get("/id/:id", (c) => {
  c.header("x-powered-by", "benchmark");
  return c.text(`${c.req.param("id")} ${c.req.query("name")}`);
});
app.post("/json", async (c) => c.json(await c.req.json()));

const port = Number(process.argv[2] ?? 3000);
// reusePort: run.sh starts one process per worker on the same port, as Lesma's workers share it.
Bun.serve({ port, hostname: "127.0.0.1", reusePort: true, fetch: app.fetch });
