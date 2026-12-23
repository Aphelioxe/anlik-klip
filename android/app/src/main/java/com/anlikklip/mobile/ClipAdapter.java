package com.anlikklip.mobile;

import android.graphics.Bitmap;
import android.os.Handler;
import android.os.Looper;
import android.view.LayoutInflater;
import android.view.View;
import android.view.ViewGroup;
import android.widget.Button;
import android.widget.ImageView;
import android.widget.LinearLayout;
import android.widget.ProgressBar;
import android.widget.TextView;

import androidx.annotation.NonNull;
import androidx.recyclerview.widget.DiffUtil;
import androidx.core.content.ContextCompat;
import androidx.recyclerview.widget.RecyclerView;

import java.util.ArrayList;
import java.util.HashSet;
import java.util.List;
import java.util.Set;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;

public class ClipAdapter extends RecyclerView.Adapter<ClipAdapter.Holder> {
    public interface Listener {
        void onPlayClip(ClipItem item);
        void onDownloadClip(ClipItem item);
        void onSelectionChanged(int selectedCount, boolean selectionMode);
    }

    private final List<ClipItem> items = new ArrayList<>();
    private final Set<String> selectedFiles = new HashSet<>();
    private static final Object PAYLOAD_PROGRESS = new Object();

    // Thumbnails only: a fling must not delay list/info requests.
    private final ExecutorService executor = Executors.newFixedThreadPool(2);
    private final Handler mainHandler = new Handler(Looper.getMainLooper());
    private final Listener listener;

    private RecyclerView recycler;
    private List<String> shown = new ArrayList<>();
    private boolean selectionMode = false;
    private String host = "";
    private int port = 47820;
    private String pin = "";

    public ClipAdapter(Listener listener) {
        this.listener = listener;
    }

    public void shutdown() {
        executor.shutdownNow();
    }

    @Override
    public void onAttachedToRecyclerView(@NonNull RecyclerView recyclerView) {
        super.onAttachedToRecyclerView(recyclerView);
        recycler = recyclerView;
    }

    public void setConnection(String host, int port, String pin) {
        boolean changed = !this.host.equals(host) || this.port != port || !this.pin.equals(pin);
        this.host = host;
        this.port = port;
        this.pin = pin;
        if (changed) notifyDataSetChanged();
    }

    public void setItems(List<ClipItem> newItems) {
        final List<String> before = shown;
        final List<String> after = new ArrayList<>(newItems.size());
        for (ClipItem c : newItems) after.add(signature(c));
        final List<ClipItem> oldItems = new ArrayList<>(items);
        final List<ClipItem> nextItems = new ArrayList<>(newItems);

        DiffUtil.DiffResult diff = DiffUtil.calculateDiff(new DiffUtil.Callback() {
            @Override public int getOldListSize() { return oldItems.size(); }
            @Override public int getNewListSize() { return nextItems.size(); }
            @Override public boolean areItemsTheSame(int o, int n) {
                return oldItems.get(o).fileName.equals(nextItems.get(n).fileName);
            }
            @Override public boolean areContentsTheSame(int o, int n) {
                return before.get(o).equals(after.get(n));
            }
        }, false);

        boolean atTop = recycler != null && !recycler.canScrollVertically(-1);
        items.clear();
        items.addAll(nextItems);
        shown = after;
        diff.dispatchUpdatesTo(this);
        // Keep new clips visible when the user is at the top of the list.
        if (atTop) recycler.scrollToPosition(0);
        retryMissingThumbnails();
    }

    private static String signature(ClipItem c) {
        return c.sizeBytes + "|" + c.date + "|" + c.durationSec + "|" + c.width + "x" + c.height
                + "|" + c.isFavorite + "|" + c.downloaded + "|" + c.downloading + "|" + c.downloadProgress;
    }

    private void retryMissingThumbnails() {
        if (recycler == null) return;
        for (int i = 0; i < recycler.getChildCount(); i++) {
            Holder holder = (Holder) recycler.getChildViewHolder(recycler.getChildAt(i));
            if (!holder.hasThumb && !holder.thumbPending && !holder.boundFile.isEmpty()) {
                loadThumbnail(holder, holder.boundFile);
            }
        }
    }

    public boolean isSelectionMode() {
        return selectionMode;
    }

    public List<ClipItem> getSelectedItems() {
        List<ClipItem> out = new ArrayList<>();
        for (ClipItem c : items) {
            if (selectedFiles.contains(c.fileName)) out.add(c);
        }
        return out;
    }

    public void selectAll() {
        selectionMode = true;
        selectedFiles.clear();
        for (ClipItem c : items) selectedFiles.add(c.fileName);
        notifyDataSetChanged();
        listener.onSelectionChanged(selectedFiles.size(), true);
    }

    public void clearSelection() {
        selectionMode = false;
        selectedFiles.clear();
        notifyDataSetChanged();
        listener.onSelectionChanged(0, false);
    }

    public void notifyClipUpdated(String fileName) {
        for (int i = 0; i < items.size(); i++) {
            if (items.get(i).fileName.equals(fileName)) {
                // Keep the diff snapshot in step with what is on screen.
                shown.set(i, signature(items.get(i)));
                notifyItemChanged(i, PAYLOAD_PROGRESS);
                return;
            }
        }
    }

    @NonNull
    @Override
    public Holder onCreateViewHolder(@NonNull ViewGroup parent, int viewType) {
        View v = LayoutInflater.from(parent.getContext()).inflate(R.layout.item_clip, parent, false);
        return new Holder(v);
    }

    @Override
    public void onBindViewHolder(@NonNull Holder holder, int position) {
        ClipItem item = items.get(position);
        holder.boundFile = item.fileName;

        boolean isSelected = selectionMode && selectedFiles.contains(item.fileName);
        holder.cardRoot.setBackgroundResource(isSelected ? R.drawable.bg_card_selected : R.drawable.bg_card);
        holder.txtSelectedBadge.setVisibility(isSelected ? View.VISIBLE : View.GONE);

        holder.txtTitle.setText(item.fileName);
        holder.txtMeta.setText(item.date + " • " + item.getFormattedSize() + " • " + item.getFormattedDuration());
        holder.txtDuration.setText(item.getFormattedDuration());
        String tag = extractGameTag(item.fileName);
        holder.txtResBadge.setText(tag.isEmpty() ? item.getResolutionLabel() : (tag + " • " + item.getResolutionLabel()));
        holder.txtFavBadge.setVisibility(item.isFavorite ? View.VISIBLE : View.GONE);

        bindDownloadState(holder, item);

        holder.imgThumb.setClipToOutline(true);
        Bitmap cached = ApiClient.peekThumbnail(host, port, item.fileName);
        holder.imgThumb.setImageBitmap(cached);
        holder.hasThumb = cached != null;
        holder.thumbPending = false;
        if (cached == null) loadThumbnail(holder, item.fileName);

        // Resolve the item at click time: unchanged cards are not rebound after a refresh.
        holder.itemView.setOnClickListener(v -> {
            ClipItem current = itemOf(holder, item);
            if (selectionMode) {
                toggleSelection(current.fileName);
            } else {
                listener.onPlayClip(current);
            }
        });

        holder.itemView.setOnLongClickListener(v -> {
            if (!selectionMode) {
                selectionMode = true;
            }
            toggleSelection(itemOf(holder, item).fileName);
            return true;
        });

        holder.btnDownload.setOnClickListener(v -> listener.onDownloadClip(itemOf(holder, item)));
    }

    @Override
    public void onBindViewHolder(@NonNull Holder holder, int position, @NonNull List<Object> payloads) {
        if (payloads.isEmpty()) {
            onBindViewHolder(holder, position);
            return;
        }
        // Download progress only: leave the thumbnail and the rest of the card alone.
        bindDownloadState(holder, items.get(position));
    }

    @Override
    public void onViewRecycled(@NonNull Holder holder) {
        holder.boundFile = "";
        holder.thumbPending = false;
    }

    private ClipItem itemOf(Holder holder, ClipItem fallback) {
        int pos = holder.getBindingAdapterPosition();
        return pos >= 0 && pos < items.size() ? items.get(pos) : fallback;
    }

    private void bindDownloadState(Holder holder, ClipItem item) {
        if (item.downloading) {
            holder.btnDownload.setEnabled(false);
            holder.btnDownload.setText(item.downloadProgress + "%");
            holder.btnDownload.setBackgroundTintList(ContextCompat.getColorStateList(holder.itemView.getContext(), R.color.bg_input));
            holder.progressDownload.setVisibility(View.VISIBLE);
            holder.progressDownload.setProgress(item.downloadProgress);
        } else if (item.downloaded) {
            holder.btnDownload.setEnabled(true);
            holder.btnDownload.setText(R.string.downloaded);
            holder.btnDownload.setBackgroundTintList(ContextCompat.getColorStateList(holder.itemView.getContext(), R.color.accent_green));
            holder.progressDownload.setVisibility(View.GONE);
        } else {
            holder.btnDownload.setEnabled(true);
            holder.btnDownload.setText(R.string.download_to_gallery);
            holder.btnDownload.setBackgroundTintList(ContextCompat.getColorStateList(holder.itemView.getContext(), R.color.accent_blue));
            holder.progressDownload.setVisibility(View.GONE);
        }
    }

    private void loadThumbnail(Holder holder, String targetFile) {
        final String h = host;
        final int p = port;
        final String code = pin;
        // A list refresh can still arrive after the Activity was destroyed.
        if (executor.isShutdown()) return;
        holder.thumbPending = true;
        executor.execute(() -> {
            // The card was recycled or rebound while this request was queued.
            if (!targetFile.equals(holder.boundFile)) return;
            Bitmap bmp = ApiClient.fetchThumbnail(h, p, code, targetFile);
            mainHandler.post(() -> {
                if (!targetFile.equals(holder.boundFile)) return;
                holder.thumbPending = false;
                if (bmp != null) {
                    holder.imgThumb.setImageBitmap(bmp);
                    holder.hasThumb = true;
                }
            });
        });
    }

    private void toggleSelection(String fileName) {
        if (selectedFiles.contains(fileName)) {
            selectedFiles.remove(fileName);
            if (selectedFiles.isEmpty()) selectionMode = false;
        } else {
            selectedFiles.add(fileName);
        }
        // Only this card changes; leaving selection mode clears its own highlight too.
        for (int i = 0; i < items.size(); i++) {
            if (items.get(i).fileName.equals(fileName)) {
                notifyItemChanged(i);
                break;
            }
        }
        listener.onSelectionChanged(selectedFiles.size(), selectionMode);
    }

    private static String extractGameTag(String fileName) {
        if (fileName == null) return "";
        int us = fileName.indexOf('_');
        if (us <= 1 || us > 20) return "";
        String prefix = fileName.substring(0, us);
        if ("Klip".equalsIgnoreCase(prefix)) return "";
        return prefix;
    }

    @Override
    public int getItemCount() {
        return items.size();
    }

    static class Holder extends RecyclerView.ViewHolder {
        volatile String boundFile = "";
        boolean hasThumb = false;
        boolean thumbPending = false;
        final LinearLayout cardRoot;
        final ImageView imgThumb;
        final TextView txtResBadge;
        final TextView txtSelectedBadge;
        final TextView txtFavBadge;
        final TextView txtDuration;
        final TextView txtTitle;
        final TextView txtMeta;
        final Button btnDownload;
        final ProgressBar progressDownload;

        Holder(@NonNull View itemView) {
            super(itemView);
            cardRoot = itemView.findViewById(R.id.cardRoot);
            imgThumb = itemView.findViewById(R.id.imgThumb);
            txtResBadge = itemView.findViewById(R.id.txtResBadge);
            txtSelectedBadge = itemView.findViewById(R.id.txtSelectedBadge);
            txtFavBadge = itemView.findViewById(R.id.txtFavBadge);
            txtDuration = itemView.findViewById(R.id.txtDuration);
            txtTitle = itemView.findViewById(R.id.txtTitle);
            txtMeta = itemView.findViewById(R.id.txtMeta);
            btnDownload = itemView.findViewById(R.id.btnDownload);
            progressDownload = itemView.findViewById(R.id.progressDownload);
        }
    }
}
