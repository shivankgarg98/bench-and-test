#!/bin/bash

# Generic memory range calculator
# Parses any line containing memory ranges in format 0xHEX-0xHEX
# Note: Ranges are [start, end) - start inclusive, end exclusive

# Function to convert hex to decimal
hex_to_dec() {
    echo $((16#${1#0x}))
}

# Function to format bytes into human-readable sizes
format_bytes() {
    local bytes=$1
    local kb=$((bytes / 1024))
    local mb=$((kb / 1024))
    local gb=$((mb / 1024))
    
    if [[ $gb -gt 0 ]]; then
        echo "$bytes bytes (${gb}GB)"
    elif [[ $mb -gt 0 ]]; then
        echo "$bytes bytes (${mb}MB)"
    elif [[ $kb -gt 0 ]]; then
        echo "$bytes bytes (${kb}KB)"
    else
        echo "$bytes bytes"
    fi
}

# Initialize totals
total_bytes=0
region_count=0

echo "Memory Range Calculator"
echo "======================"
echo

# Read from stdin
while IFS= read -r line; do
    # Find all memory ranges in format 0xHEX-0xHEX
    # This regex captures ranges with or without surrounding brackets/text
    while [[ $line =~ (0x[0-9a-fA-F]+)[[:space:]]*-[[:space:]]*(0x[0-9a-fA-F]+) ]]; do
        start_hex="${BASH_REMATCH[1]}"
        end_hex="${BASH_REMATCH[2]}"
        
        # Convert to decimal
        start_dec=$(hex_to_dec "$start_hex")
        end_dec=$(hex_to_dec "$end_hex")
        
        # Calculate size (end - start)
        size=$((end_dec - start_dec))
        
        # Skip if size is negative or zero
        if [[ $size -le 0 ]]; then
            # Remove the matched portion to continue searching
            line=${line#*"${BASH_REMATCH[0]}"}
            continue
        fi
        
        # Add to total
        total_bytes=$((total_bytes + size))
        region_count=$((region_count + 1))
        
        # Print this range
        printf "%4d: %s - %s = %s\n" \
            "$region_count" "$start_hex" "$end_hex" "$(format_bytes $size)"
        
        # Remove the matched portion to find next range in same line
        line=${line#*"${BASH_REMATCH[0]}"}
    done
done

# Print summary
echo
echo "======================"
echo "Summary:"
echo "  Total regions: $region_count"
echo "  Total size: $(format_bytes $total_bytes)"

# Also show precise values
if command -v bc &> /dev/null; then
    total_kb=$(echo "scale=2; $total_bytes / 1024" | bc)
    total_mb=$(echo "scale=2; $total_bytes / 1048576" | bc)
    total_gb=$(echo "scale=2; $total_bytes / 1073741824" | bc)
else
    total_kb=$(awk "BEGIN {printf \"%.2f\", $total_bytes / 1024}")
    total_mb=$(awk "BEGIN {printf \"%.2f\", $total_bytes / 1048576}")
    total_gb=$(awk "BEGIN {printf \"%.2f\", $total_bytes / 1073741824}")
fi

echo "  Precise: ${total_kb} KB / ${total_mb} MB / ${total_gb} GB"

