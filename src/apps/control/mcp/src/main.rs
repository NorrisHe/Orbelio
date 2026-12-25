use rmcp::{
    ErrorData, ServerHandler, ServiceExt,
    model::{
        CallToolRequestParams, CallToolResponse, CallToolResult, ContentBlock, ListToolsResult,
        PaginatedRequestParams, ProtocolVersion, ServerCapabilities, ServerConfig, Tool,
        ToolAnnotations,
    },
    service::{RequestContext, RoleServer},
    transport::stdio,
};
use serde_json::{Value, json};
use std::{borrow::Cow, io, sync::Arc, time::Duration};
use tokio::io::{AsyncBufReadExt, AsyncReadExt, AsyncWriteExt, BufReader};

const TOOLS: [(&str, &str); 4] = [
    (
        "orbelio_list_instances",
        "Find the Viewer on this local endpoint.",
    ),
    (
        "orbelio_get_context",
        "Get the Viewer's current scene, camera, timeline and capabilities.",
    ),
    (
        "orbelio_get_scene",
        "Read the current scene's Inspector fields.",
    ),
    (
        "orbelio_get_performance",
        "Read the current viewport's performance summary.",
    ),
];
const CAMERA_TOOLS: [(&str, &str); 4] = [
    (
        "orbelio_set_camera",
        "Set a pinhole camera pose and return an operation to track its GPU completion.",
    ),
    (
        "orbelio_fit_camera",
        "Fit the active scene in the viewport.",
    ),
    ("orbelio_reset_camera", "Reset the active viewport camera."),
    (
        "orbelio_get_operation",
        "Poll a recent operation for its completion status.",
    ),
];
const REQUEST_LIMIT: usize = 8192;
const REPLY_LIMIT: u64 = 12 * 1024 * 1024;
const PIPE_DEADLINE: Duration = Duration::from_secs(5);

struct Viewer {
    endpoint: String,
    tools: Vec<Tool>,
}

impl Viewer {
    fn new(endpoint: String) -> Result<Self, Box<dyn std::error::Error>> {
        let (profile, id) = endpoint
            .strip_prefix("Orbelio-")
            .and_then(|value| value.split_once("control-"))
            .ok_or("Expected an Orbelio-control endpoint name")?;
        let (profile, artifact) = profile
            .strip_suffix("artifact-")
            .map_or((profile, false), |profile| (profile, true));
        if !matches!(profile, "" | "camera-" | "viewport-" | "model-") {
            return Err("Invalid Orbelio-control endpoint profile".into());
        }
        let model = profile == "model-";
        let viewport = model || profile == "viewport-";
        let camera = viewport || profile == "camera-";
        if id.len() != 36
            || !id.bytes().enumerate().all(|(index, ch)| {
                if [8, 13, 18, 23].contains(&index) {
                    ch == b'-'
                } else {
                    ch.is_ascii_hexdigit()
                }
            })
        {
            return Err("Invalid Orbelio-control endpoint name".into());
        }
        let contract: Value = serde_json::from_str(include_str!("../../contracts/v0.json"))?;
        let definitions = contract["tools"]
            .as_array()
            .ok_or("Missing tool contract")?;
        let camera_tools = if camera {
            CAMERA_TOOLS.as_slice()
        } else if artifact {
            &CAMERA_TOOLS[3..]
        } else {
            &[]
        };
        let mut tools = Vec::with_capacity(TOOLS.len() + camera_tools.len());
        let viewport_tools = [
            (
                "orbelio_set_render_settings",
                "Set rendering controls and wait for the matching GPU snapshot.",
            ),
            (
                "orbelio_set_playback",
                "Apply playback and loop settings to the current timeline.",
            ),
            (
                "orbelio_seek",
                "Seek to a time and track the resulting GPU frame.",
            ),
        ];
        let viewport_tools = if viewport {
            viewport_tools.as_slice()
        } else {
            &[]
        };
        let model_tools = [
            (
                "orbelio_open_scene",
                "Open a single-file model relative to an authorized model root.",
            ),
            (
                "orbelio_unload_scene",
                "Release the current scene and wait for the empty viewport.",
            ),
            (
                "orbelio_cancel_operation",
                "Cancel a pending model load and keep the previous scene.",
            ),
        ];
        let model_tools = if model { model_tools.as_slice() } else { &[] };
        let artifact_tools = [
            (
                "orbelio_capture_viewport",
                "Capture the designated GPU viewport snapshot as PNG.",
            ),
            (
                "orbelio_export_camera",
                "Export camera calibration and pose for the designated snapshot.",
            ),
            (
                "orbelio_get_artifact",
                "Retrieve a recent artifact as metadata, an image, or JSON.",
            ),
        ];
        let artifact_tools = if artifact {
            artifact_tools.as_slice()
        } else {
            &[]
        };
        for &(name, description) in TOOLS
            .iter()
            .chain(camera_tools)
            .chain(viewport_tools)
            .chain(model_tools)
            .chain(artifact_tools)
        {
            let definition = definitions
                .iter()
                .find(|tool| tool["name"] == name)
                .ok_or("Missing tool definition")?;
            let mut input = definition["inputSchema"]
                .as_object()
                .ok_or("Missing input schema")?
                .clone();
            input.insert("$defs".into(), contract["$defs"].clone());
            if name == "orbelio_get_performance" {
                input["properties"]["view"]["enum"] = json!(["summary"]);
                input["properties"]
                    .as_object_mut()
                    .ok_or("Missing performance properties")?
                    .remove("maxSamples");
            }
            if name == "orbelio_get_operation" {
                input["properties"]["waitMs"] = json!({"const": 0});
            }
            let mut output = definition["outputSchema"]
                .as_object()
                .ok_or("Missing output schema")?
                .clone();
            output.insert("$defs".into(), contract["$defs"].clone());
            let read_only = definition["scope"]
                .as_str()
                .is_some_and(|scope| scope.ends_with(":read") && scope != "capture:read");
            let destructive = matches!(
                name,
                "orbelio_open_scene"
                    | "orbelio_unload_scene"
                    | "orbelio_capture_viewport"
                    | "orbelio_export_camera"
            );
            tools.push(
                Tool::new(name, description, Arc::new(input))
                    .with_raw_output_schema(Arc::new(output))
                    .annotate(
                        ToolAnnotations::new()
                            .read_only(read_only)
                            .destructive(destructive)
                            .open_world(false),
                    ),
            );
        }
        Ok(Self { endpoint, tools })
    }

    async fn request(&self, mut request: Vec<u8>) -> io::Result<Value> {
        #[cfg(windows)]
        let mut connection = {
            use tokio::net::windows::named_pipe::ClientOptions;
            let path = format!(r"\\.\pipe\{}", self.endpoint);
            loop {
                match ClientOptions::new().open(&path) {
                    Err(error) if error.raw_os_error() == Some(231) => {
                        tokio::time::sleep(Duration::from_millis(20)).await;
                    }
                    result => break result?,
                }
            }
        };
        #[cfg(unix)]
        let mut connection =
            tokio::net::UnixStream::connect(std::env::temp_dir().join(&self.endpoint)).await?;

        request.push(b'\n');
        connection.write_all(&request).await?;
        let mut reply = Vec::new();
        BufReader::new(connection)
            .take(REPLY_LIMIT + 1)
            .read_until(b'\n', &mut reply)
            .await?;
        if reply.len() as u64 > REPLY_LIMIT || reply.last() != Some(&b'\n') {
            return Err(io::Error::new(
                io::ErrorKind::InvalidData,
                "Invalid local Viewer reply",
            ));
        }
        Ok(serde_json::from_slice(&reply)?)
    }
}

impl ServerHandler for Viewer {
    fn get_info(&self) -> ServerConfig {
        ServerConfig::new(ServerCapabilities::builder().enable_tools().build()).with_instructions(
            "Use instance discovery first, then pass the returned target IDs to Viewer tools.",
        )
    }

    fn supported_protocol_versions(&self) -> Cow<'static, [ProtocolVersion]> {
        Cow::Borrowed(&[ProtocolVersion::V_2026_07_28, ProtocolVersion::V_2025_11_25])
    }

    async fn list_tools(
        &self,
        _request: Option<PaginatedRequestParams>,
        _context: RequestContext<RoleServer>,
    ) -> Result<ListToolsResult, ErrorData> {
        Ok(ListToolsResult::with_all_items(self.tools.clone()))
    }

    async fn call_tool(
        &self,
        request: CallToolRequestParams,
        _context: RequestContext<RoleServer>,
    ) -> Result<CallToolResponse, ErrorData> {
        if !self.tools.iter().any(|tool| tool.name == request.name) {
            return Err(ErrorData::invalid_params(
                "Tool is unavailable on this Viewer endpoint",
                None,
            ));
        }
        let arguments = request.arguments.unwrap_or_default();
        let payload = serde_json::to_vec(&json!({"method": request.name, "arguments": arguments}))
            .map_err(|error| ErrorData::internal_error(error.to_string(), None))?;
        if payload.len() >= REQUEST_LIMIT {
            return Err(ErrorData::invalid_params(
                "Local inspection request is too large",
                None,
            ));
        }
        let mut value = tokio::time::timeout(PIPE_DEADLINE, self.request(payload))
            .await
            .map_err(|_| ErrorData::internal_error("Viewer inspection request timed out", None))?
            .map_err(|error| {
                ErrorData::internal_error(format!("Local Viewer unavailable: {error}"), None)
            })?;
        if value["ok"].as_bool() == Some(false) {
            return Ok(CallToolResult::structured_error(value).into());
        }
        if value["ok"].as_bool() != Some(true) {
            return Err(ErrorData::internal_error("Invalid inspection result", None));
        }
        if request.name == "orbelio_get_artifact"
            && value["artifact"]["mimeType"] == "image/png"
            && value["data"].is_string()
        {
            let data = value["data"].take();
            let mut result = CallToolResult::structured(value);
            result.content.push(ContentBlock::image(
                data.as_str().unwrap_or_default(),
                "image/png",
            ));
            return Ok(result.into());
        }
        Ok(CallToolResult::structured(value).into())
    }
}

#[tokio::main]
async fn main() -> Result<(), Box<dyn std::error::Error>> {
    let mut args = std::env::args().skip(1);
    let endpoint = args
        .next()
        .filter(|_| args.next().is_none())
        .ok_or("Usage: orbelio-mcp <Viewer endpoint>")?;
    Viewer::new(endpoint)?
        .serve(stdio())
        .await?
        .waiting()
        .await?;
    Ok(())
}
