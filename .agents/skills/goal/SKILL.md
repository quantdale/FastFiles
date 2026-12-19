---
name: goal
description: Resume the repository's planner-generated or native development campaign.
type: prompt
whenToUse: When the user asks to continue, resume, execute, or finish the current development goal.
disableModelInvocation: false
---
Read applicable `AGENTS.md`, `openspec/lifecycle.json`, and active OpenSpec files under `openspec/changes/`. Inspect current Git/implementation and resume the first genuinely incomplete requirement autonomously through validation, state updates, commits, and pushes. If no active campaign exists, report that a planner pass is required.