set -o errexit

curl --fail-with-body \
    --header "Api-User: ${EVERGREEN_API_USER}" \
    --header "Api-Key: ${EVERGREEN_API_KEY}" \
    -L https://evergreen.mongodb.com/rest/v2/tasks/${PROMOTE_TASK_ID} \
    --output ./debug_task_data.json

echo ".................."
echo "promoted task data"
echo ".................."

cat debug_task_data.json

# Only a package task can be promoted: its "Dist Tarball" and "Dist Debugsymbols" artifacts are
# what get published.
promote_task_display_name=$(cat debug_task_data.json | jq -r ".display_name")
if [ "$promote_task_display_name" != "package" ]; then
    echo "task '$PROMOTE_TASK_ID' is a '$promote_task_display_name' task; only 'package' tasks can be promoted"
    exit 1
fi
debug_artifact_name="Dist Debugsymbols"
promote_dist_task_id="$PROMOTE_TASK_ID"

fetch_address=$(cat debug_task_data.json | jq -r --arg name "$debug_artifact_name" '.artifacts[] | select(.name == $name) | .url' | head -n 1)
if [ -z "$fetch_address" ]; then
    echo "task '$PROMOTE_TASK_ID' has no '$debug_artifact_name' artifact"
    exit 1
fi

if [[ "$fetch_address" =~ ".zip" ]]; then
    promote_extension="zip"
else
    promote_extension="tgz"
fi

if [ -z "$PROMOTE_PROJECT_IDENTIFIER" ]; then
    promote_project_identifier=$(cat debug_task_data.json | jq -r ".project_identifier")
else
    promote_project_identifier=$PROMOTE_PROJECT_IDENTIFIER
fi

promote_version_id=$(cat debug_task_data.json | jq -r ".version_id")
promote_build_id=$(cat debug_task_data.json | jq -r ".build_id")
promote_build_variant=$(cat debug_task_data.json | jq -r ".build_variant")
artifact_address="https://internal-downloads.mongodb.com/server-custom-builds/${promote_project_identifier}/${promote_version_id}/${promote_build_variant}/${promote_build_id}/mongo-debugsymbols.${promote_extension}"

cat <<EOT >./debug-promote-expansions.yml
promote_dist_task_id: "$promote_dist_task_id"
promote_cdn_address_debug: "$artifact_address"
EOT

echo ".................."
echo "package debug symbols promote expansions"
echo ".................."

cat ./debug-promote-expansions.yml

echo ""
echo "The debug symbols will be accessible at '$artifact_address'"
echo ""

echo "fetching debug symbols from $fetch_address"

curl --fail-with-body -L $fetch_address --output "mongo-debugsymbols.$promote_extension"

attach_body=$(printf '[
    {
        "name": "Custom Build Debug Symbols URL",
        "link": "%s",
        "visibility": "public"
    }
]' "$artifact_address")

echo "$attach_body" >./attach-address-debug.json
