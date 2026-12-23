# Plan first and suggestions (`plan`, `direct`)

## Plan first

When the user wants to decide before anything changes ("show me what you would cut"): `edit` with
`plan:true` checks every op like `dry_run`, changes nothing and answers `plan {id, steps:[{n, op, why, summary,
changes}]}`; show the steps, then `edit` with `plan_id` and `run` (`[1,2,4]` or `"all"`: one edit, one undo step)
or `discard:true`. A plan is void once the project changes (`PLAN_STALE`: plan again).

## Suggestions with reasons, then one edit

`direct` with a `recipe` - `short`, `highlights` (moments of any
material), `talk` (pauses and fillers of a timeline), `template` (shots for a content template's clip fields),
`script` (the takes of each sentence) - changes nothing and answers a `session` (`d3-7f2a`) whose `suggestions` each
have `from_s`/`to_s` (source seconds), a `reason` (`text`) and `on`. Show them or choose, then `direct` `session`
`"d3-7f2a"` `apply` `{"on":"all"}` (or `on:[1,4]`, `adjust:[{n, from_s, to_s}]`, `order`) = one edit, one undo step;
`plan:true` makes a normal plan. Without `project`, apply makes a new project in the folder for projects (the
app's setting, else `<Videos>/schneidi`; `project_dir` for another) - never next to the recordings. The project
opens on the result; short, highlights and script level it to -14 LUFS behind the master limiter
(`options.target_lufs`, false = keep the sound as recorded). Sessions last a day; `SESSION_STALE` (the material or
timeline changed) or
`SESSION_EXPIRED` = suggest again. Every analysis is cached per file, so a second recipe is quick.
