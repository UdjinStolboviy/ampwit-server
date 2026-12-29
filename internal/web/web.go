// Package web holds the server's page: plain files, no build step.
package web

import "embed"

//go:embed *.html *.js *.css *.png i18n/*.json
var Files embed.FS
