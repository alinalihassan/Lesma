-- wrk script for POST /json (run.sh).
wrk.method = "POST"
wrk.body = '{"hello":"world","items":[1,2,3],"nested":{"ok":true,"name":"lesma"}}'
wrk.headers["Content-Type"] = "application/json"
