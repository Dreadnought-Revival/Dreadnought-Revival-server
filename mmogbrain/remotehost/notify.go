package remotehost

// Notification to the operator's Discord channel (DN_HOSTS_DISCORD_WEBHOOK):
// the owner's name, the country and a short summary. Never an address.

import (
	"bytes"
	"encoding/json"
	"net/http"
	"time"

	"github.com/sirupsen/logrus"
)

var webhookClient = &http.Client{Timeout: 8 * time.Second}

// DiscordNotifier posts to url; "" does nothing. It does not block the caller.
func DiscordNotifier(url string, log logrus.FieldLogger) func(string) {
	if url == "" {
		return func(string) {}
	}
	return func(text string) {
		body, err := json.Marshal(map[string]any{
			"content":          clean(text, 1800),
			"allowed_mentions": map[string]any{"parse": []string{}},
		})
		if err != nil {
			return
		}
		go func() {
			resp, err := webhookClient.Post(url, "application/json", bytes.NewReader(body))
			if err != nil {
				// The error would carry the webhook's URL, which is a secret.
				log.Warn("match hosts: the Discord notification failed")
				return
			}
			_ = resp.Body.Close()
			if resp.StatusCode >= 300 {
				log.WithField("status", resp.StatusCode).Warn("match hosts: Discord refused the notification")
			}
		}()
	}
}
